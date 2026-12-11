/// @file
/// @brief The INDEPENDENT surface-cache mechanism (`ISurfaceCacheService`): six-face axis-aligned mesh
///        cards, a variable-size 2D binary-buddy atlas, the STATIC G-Buffer capture / temporal Compute
///        relighting split (Albedo / Normal / Depth / HDR Radiance atlases), an octahedral probe codec
///        with a mirrored 1-texel guard border, a native `TextureCube` sky bake plus its 9-coefficient
///        L2 spherical-harmonic ambient term, and the standard GLSL snippet a consumer includes
///        (`KSurfaceCacheGlsl`: texel-exact card projection, depth anti-leak gate, normal^4 six-face
///        blend).
///
/// Why the pipeline is SPLIT into "capture once" and "relight every frame":
///   - A card's **Albedo / Normal / Depth** is a property of the GEOMETRY. It is captured once, when the
///     object registers, and it never changes again — that is what makes a static G-Buffer cheap.
///   - A card's **radiance** is a property of the LIGHTING. It is recomputed by a pure compute pass that
///     reads the three static atlases and writes one HDR atlas. Rotating the sun therefore costs a few
///     microseconds of compute per card instead of a full geometry re-render, which is exactly the
///     UE5-Lumen mechanism this plugin mirrors.
///   - The four atlases share ONE 2D coordinate space (the buddy atlas), so `atlasUv` computed once
///     addresses albedo, normal, depth and radiance identically — one address, four images.
///
/// The **depth gate** is what makes a card projection usable at all. A card is an orthographic
/// projection, so a second surface behind the first one lands on the SAME texel. Storing the card-local
/// linear depth per texel and rejecting a sample whose interpolated depth disagrees with it is what
/// keeps light from bleeding through a thin wall into the room behind it.
///
/// WAVE 2 / W2-2 (this revision) extended the mechanism along five axes, each documented in the section
/// that implements it:
///   - **SC-02 / SC-03 (page table)**: the atlas is carved into `128 x 128` PHYSICAL PAGES
///     (`KSurfaceCachePhysicalPageSize`), a card sub-allocates a `2^ResLevel` tile inside one page, the
///     page slots come from the shared Wave-1 `FBinaryHeapPageAllocator`, and the resolution follows a
///     camera DISTANCE (`ComputeCardDistanceResolution`) with UE's `2500` reassignment penalty and a
///     per-frame commit budget. Section 1b.
///   - **SC-06 (`CardLookup[6]`)**: `FSurfaceCacheMeshCardsGpu` -- one 80-byte record per object with a
///     per-direction `(first, count)` run, so a shading point reads 6 card records instead of 64. 5b.
///   - **SC-08 (capture encoding)**: `ESurfaceCacheCaptureEncodingType::SqrtAlbedo` (sqrt albedo +
///     Opacity + a 2-channel normal with `w = bValid` + a 16-bit depth whose `1.0` means empty), the
///     `CaptureObjectWithMaterialPass` bridge to the Material plugin, and the Opacity / Emissive layers.
///   - **SC-09 (bilinear / mip)**: the `127`-texel virtual page, `SurfaceCacheCardEdgeX/Y` and the
///     cone -> mip rule.
///   - **SC-11 (concave cards)**: `FMeshCardBuildDesc::bMultiCardPerDirection` enables the ported voxel
///     clustering, so a concave asset gets several same-direction cards instead of one bridging rect.
///
/// WAVE 3 / W3-2 (this revision) closes the three remaining SC gaps:
///   - **SC-07 (tile lighting + real occlusion)**: the `8 x 8` CARD TILE (`KSurfaceCacheCardTileSize`,
///     section 5c) replaces the fixed `ceil(128/8)^2` grid, so a `16`-texel card dispatches FOUR
///     workgroups instead of `256` (a 64x waste removed); the per-tile SHADOW MASK (5e, 7-bit factor +
///     1-bit complete, atomic accumulate) carries the result of a REAL per-texel SDF / shadow-map trace
///     biased by UE's slope-adaptive routines; `FSurfaceCacheLightGpu` (5d) is the standard local-light
///     record the Stage-3 Clustered Light Grid is expected to emit, and the sun keeps its existing
///     `FSurfaceCacheLightingParams` API untouched.
///   - **SC-10 (real 1-bounce + second moment + sky SH)**: `FSurfaceCacheHistoryParams` (4b) and
///     `FSurfaceCacheHistoryState` define the `NumFramesAccumulated` / `SecondMoment` accumulation whose
///     instantaneous weight is driven by the measured deviation, and
///     `EvaluateSkyShIrradianceAoCone` wires the baked L2 SH into the relight with UE's `CosThetaAO` cone.
///   - **SC-13 (feedback loop + distance buckets + radiance cache)**: `FSurfaceCacheFeedbackEntryGpu` (5f)
///     is the GPU feedback record (UE's two-word packing), `SelectSurfaceCacheRefreshRequestsByDistanceBucket`
///     is the 16-exponential-bucket budget truncation, and section 5g turns the previously dead octahedral
///     probe codec into a `SampleRadianceCacheInterpolated` layer with the UE parallax / cone-mip /
///     stochastic-trilinear mathematics.
///
/// @note This header is PURE MECHANISM: `Math` + the header-only `RHI.Interfaces` only. It names no
///       `NanoMesh` / `GPUDriven` / `VirtualTexture` / `SpatialAccel` / `VoxelSDF` / `Material` symbol, so
///       `SurfaceCache.dll` imports nothing but `MahoCore.dll + CRT + KERNEL32.dll` and installs in a
///       CLI / cook process with no device at all (the CPU half — card build, buddy atlas, octahedral
///       codec, SH evaluation, the page-table arithmetic — needs no `IRHI`).
#pragma once

#include <Math/IMath.h>
#include <RHI/IRHI.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <type_traits>
#include <vector>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The card geometry contract (a card is a rectangle in the object's own space)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Directions a mesh card can face, in the fixed order the plugin enumerates them.
///
/// The order is load-bearing: the card builder walks `0..5`, so a card's `DirectionIndex` is also its
/// position in a full six-face set, and a regression can assert "a closed box produced all six".
enum class ESurfaceCardDirection : std::uint32_t
{
	PositiveX = 0,
	NegativeX = 1,
	PositiveY = 2,
	NegativeY = 3,
	PositiveZ = 4,
	NegativeZ = 5,
};

/// @brief Number of axis-aligned faces a mesh card set can cover (`6`).
inline constexpr std::uint32_t KSurfaceCardDirectionCount = 6;

/// @brief Smallest card edge the atlas allocator and the resolution ladder support (`16` texels).
inline constexpr std::uint32_t KSurfaceCardMinResolution = 16;

/// @brief Largest card edge (`128` texels): the buddy atlas leaf ladder is `16/32/64/128`.
inline constexpr std::uint32_t KSurfaceCardMaxResolution = 128;

/// @brief How many texels per world unit a card wants at resolution-selection time (`64 / m`).
///
/// A `2 m x 2 m` face therefore asks for `128 x 128`, a `1 m x 1 m` one for `64 x 64`, and a `0.25 m`
/// decal for the `16` floor. The rule is deterministic because it only depends on the projected area.
inline constexpr float KSurfaceCardTexelsPerUnit = 64.0f;

/// @brief Sentinel returned where an index / object / rect is not valid.
inline constexpr std::uint32_t KSurfaceCacheInvalidIndex = 0xFFFFFFFFu;

/// @brief Largest number of cards one `SurfaceCache` instance will track (SSBO budget).
///
/// Gap #2 / 2.2 raised this from `64` (ten box objects) to `512`: a UE-imported hall is one room whose
/// indirect light comes from its floor, four walls, roof and a dozen machines, and ten objects described
/// ten of them. The ceiling is a COMPILE-TIME capacity (it sizes the two per-card CPU mirrors and the
/// two SSBOs, `512 * 112 B` and `512 * 80 B` -- ~100 KiB, not a texture), so raising it costs memory that
/// scales with the CARD table and nothing else. The ATLAS is the real budget and stays the caller's
/// choice (`FSurfaceCacheConfig::AtlasSize`); `MeshFeature` asks for `2048`, which is 1024 physical pages
/// of 128 texels -- enough for 384 cards at the finest level and the reason 64 objects fit at all.
inline constexpr std::uint32_t KSurfaceCacheMaxCards = 512;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1b) SC-02 / SC-03: the PHYSICAL PAGE + ResLevel ladder (ported from UE 5.6 Lumen)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Edge of one PHYSICAL surface-cache page, in texels (`128`).
///
/// Ported from UE 5.6: `Engine/Source/Runtime/Renderer/Private/Lumen/Lumen.h:38-47`
/// (`Lumen::PhysicalPageSize = 128`). The page is the unit the page pool allocates: every card
/// sub-allocates a `2^ResLevel` square inside a page, and a card that needs a whole page is aligned to
/// the page grid, so one page is always owned by exactly one or more whole cards.
inline constexpr std::uint32_t KSurfaceCachePhysicalPageSize = 128;

/// @brief Edge of the USABLE part of a page, in texels (`127` = `PhysicalPageSize - 1`).
///
/// Ported from UE 5.6 `Lumen::VirtualPageSize = PhysicalPageSize - 1` ("0.5 texel border around page"):
/// a full-page card stores its content in the page's `128 x 128` texels but a bilinear tap is only ever
/// placed on the inner `127 x 127` texel CENTRES, so the half-texel footprint of the outermost tap can
/// never straddle the page boundary into a neighbouring card. That one constant is what makes
/// `LinearClamp` sampling leak-free -- the reason the pre-SC-02 code had to use `NearestClamp`.
inline constexpr std::uint32_t KSurfaceCacheVirtualPageSize = KSurfaceCachePhysicalPageSize - 1u;

static_assert(KSurfaceCacheVirtualPageSize == 127u,
	"a page is 128 physical texels with 127 usable ones: the 0.5-texel border IS the anti-bleed margin");

/// @brief The half-texel border a full-page card keeps on every side (`0.5`).
inline constexpr float KSurfaceCachePageBorderTexels = 0.5f;

/// @brief `Lumen::MinResLevel`: the coarsest neighbour pow2 of a virtual page (`2^3 = 8` texels).
inline constexpr std::uint32_t KSurfaceCacheMinResLevel = 3u;

/// @brief `Lumen::MaxResLevel`: the finest (`2^11 = 2048` texels).
inline constexpr std::uint32_t KSurfaceCacheMaxResLevel = 11u;

/// @brief `Lumen::SubAllocationResLevel`: `log2(PhysicalPageSize)` (`7`), i.e. one page == level 7.
inline constexpr std::uint32_t KSurfaceCacheSubAllocationResLevel = 7u;

/// @brief ResLevel of the smallest card this plugin builds (`16` texels == `2^4`).
inline constexpr std::uint32_t KSurfaceCardMinResLevel = 4u;

/// @brief ResLevel of the largest card this plugin builds (`128` texels == `2^7` == one whole page).
inline constexpr std::uint32_t KSurfaceCardMaxResLevel = 7u;

static_assert((1u << KSurfaceCardMinResLevel) == KSurfaceCardMinResolution,
	"the card ladder's coarse end is res level 4");
static_assert((1u << KSurfaceCardMaxResLevel) == KSurfaceCardMaxResolution,
	"a card's finest res level is exactly one physical page");
static_assert((1u << KSurfaceCacheSubAllocationResLevel) == KSurfaceCachePhysicalPageSize,
	"SubAllocationResLevel is log2(PhysicalPageSize): one physical page is res level 7");
static_assert(KSurfaceCacheMinResLevel <= KSurfaceCardMinResLevel
		&& KSurfaceCardMaxResLevel <= KSurfaceCacheMaxResLevel,
	"the card ladder (4..7) lives inside Lumen's own ResLevel range (3..11)");

/// @brief `floor(log2(Value))`, and `0` for `Value <= 1` (UE's `FMath::FloorLog2` contract).
[[nodiscard]] constexpr std::uint32_t SurfaceCardFloorLog2(std::uint32_t Value) noexcept
{
	std::uint32_t Result = 0u;
	while (Value > 1u)
	{
		Value >>= 1u;
		++Result;
	}
	return Result;
}

/// @brief The per-axis resolution of one card, as a pair of ResLevels (SC-02).
///
/// A card is NOT forced to be square any more: `LumenMeshCards.cpp:1235-1287`
/// (`FLumenCard::GetMipMapDesc`) gives the long axis the extra levels and hands the short axis the
/// shortfall, which is what stops a `4 m x 0.5 m` wall from burning a square `128 x 128` allocation.
struct FSurfaceCardResolution
{
	std::uint32_t ResLevelX = KSurfaceCardMinResLevel; ///< `log2(ResolutionX)`, clamped to `4..7`
	std::uint32_t ResLevelY = KSurfaceCardMinResLevel; ///< `log2(ResolutionY)`, clamped to `4..7`

	[[nodiscard]] constexpr std::uint32_t GetResolutionX() const noexcept
	{
		return 1u << ResLevelX;
	}

	[[nodiscard]] constexpr std::uint32_t GetResolutionY() const noexcept
	{
		return 1u << ResLevelY;
	}

	/// @brief `true` when the two axes really are the same edge (the legacy square-card case).
	[[nodiscard]] constexpr bool IsSquare() const noexcept
	{
		return ResLevelX == ResLevelY;
	}

	[[nodiscard]] constexpr bool operator==(const FSurfaceCardResolution&) const noexcept = default;
};

/// @brief SC-02: the aspect-ratio ResLevel bias, ported from UE 5.6 Lumen.
///
/// Ported from UE 5.6: `Engine/Source/Runtime/Renderer/Private/Lumen/LumenMeshCards.cpp:1235-1250`
/// (`FLumenCard::ResLevelToResLevelXYBias`):
///
///   `CardAspect = ExtentX / ExtentY`
///   `if (CardAspect >= 1) Bias.Y = FloorLog2(Round(CardAspect));`
///   `else                 Bias.X = FloorLog2(Round(1 / CardAspect));`
///   `Bias = clamp(Bias, 0, MaxResLevel - MinResLevel);`
///   `ResLevelX = clamp(ResLevel - Bias.X, MinResLevel, MaxResLevel);`
///   `ResLevelY = clamp(ResLevel - Bias.Y, MinResLevel, MaxResLevel);`
///
/// `ExtentX` / `ExtentY` are the card's HALF extents (the ratio is identical for the full extents, so
/// the port is exact). A square card yields `Bias == (0, 0)` and therefore `ResolutionX == ResolutionY`,
/// which is what keeps every pre-SC-02 caller byte-compatible.
///
/// @param ResLevel The isotropic ResLevel the budget granted (`4..7` for this plugin's ladder).
/// @param ExtentX  Half extent along the card's `+u` axis (world units, `> 0`).
/// @param ExtentY  Half extent along the card's `+v` axis (world units, `> 0`).
[[nodiscard]] inline FSurfaceCardResolution ComputeCardAspectBiasedResolution(std::uint32_t ResLevel,
	float ExtentX, float ExtentY) noexcept
{
	FSurfaceCardResolution Resolution;
	const float SafeX = (ExtentX > 0.0f) ? (std::min)(ExtentX, 1.0e6f) : 1.0f;
	const float SafeY = (ExtentY > 0.0f) ? (std::min)(ExtentY, 1.0e6f) : 1.0f;
	// The aspect is clamped to `[1/1024, 1024]` before the `Round()` below: a card with a 1e-9 m extent
	// would otherwise overflow the `uint32_t` cast of `1 / CardAspect` (undefined behaviour on the way in,
	// a nonsense bias on the way out).
	const float RawAspect = SafeX / SafeY;
	const float CardAspect = (std::max)(1.0f / 1024.0f, (std::min)(RawAspect, 1024.0f));

	std::int32_t BiasX = 0;
	std::int32_t BiasY = 0;
	if (CardAspect >= 1.0f)
	{
		// Wide card: the SHORT axis (v) pays for the aspect, the long one keeps the granted level.
		const std::uint32_t Rounded = static_cast<std::uint32_t>(CardAspect + 0.5f);
		BiasY = static_cast<std::int32_t>(SurfaceCardFloorLog2(Rounded));
	}
	else
	{
		const float Inverse = 1.0f / CardAspect;
		const std::uint32_t Rounded = static_cast<std::uint32_t>(Inverse + 0.5f);
		BiasX = static_cast<std::int32_t>(SurfaceCardFloorLog2(Rounded));
	}
	// UE clamps the bias to Lumen's own ResLevel span; the RESULT is then clamped onto this plugin's card
	// ladder (4..7), which is strictly narrower, so the clamp below is the one that decides.
	constexpr std::int32_t KMaxBias = static_cast<std::int32_t>(
		KSurfaceCacheMaxResLevel - KSurfaceCacheMinResLevel);
	BiasX = (std::max)(0, (std::min)(BiasX, KMaxBias));
	BiasY = (std::max)(0, (std::min)(BiasY, KMaxBias));

	const std::int32_t Base = static_cast<std::int32_t>(
		(std::max)(KSurfaceCardMinResLevel, (std::min)(ResLevel, KSurfaceCardMaxResLevel)));
	const std::int32_t MinLevel = static_cast<std::int32_t>(KSurfaceCardMinResLevel);
	const std::int32_t MaxLevel = static_cast<std::int32_t>(KSurfaceCardMaxResLevel);
	Resolution.ResLevelX = static_cast<std::uint32_t>((std::max)(MinLevel,
		(std::min)(Base - BiasX, MaxLevel)));
	Resolution.ResLevelY = static_cast<std::uint32_t>((std::max)(MinLevel,
		(std::min)(Base - BiasY, MaxLevel)));
	return Resolution;
}

/// @brief SC-02: the tuning of the distance -> ResLevel mapping (UE's `r.LumenScene.*` cvars).
///
/// Every field is a direct counterpart of a UE 5.6 constant:
///   - `TexelDensityScale`           `GLumenSceneCardTexelDensityScale`,
///   - `MaxTexelDensity`             `GLumenSceneCardMaxTexelDensity` (the "constant resolution in the
///                                   far field" ceiling, expressed as texels per world unit),
///   - `MaxDistanceFromCamera`       `MaxDistanceFromCamera` (a card beyond it is not visible at all),
///   - `ResolutionScale`             `FLumenCard::ResolutionScale` (a per-card multiplier),
///   - `ReallocationPenaltyDistance` `2500.0f` from `LumenSceneRendering.cpp:762-770`.
struct FSurfaceCardResolutionParams
{
	float         TexelDensityScale = 0.5f;   ///< texels per world unit per unit distance
	float         MaxTexelDensity = 16.0f;    ///< texels per world unit, distance independent (far field)
	float         MaxDistanceFromCamera = 5000.0f; ///< beyond this a card is not requested at all
	float         ResolutionScale = 1.0f;     ///< per-card multiplier (UE's `ResolutionScale`)
	float         ReallocationPenaltyDistance = 2500.0f; ///< the SC-02 anti-thrash penalty
	std::uint32_t MinCardResolution = KSurfaceCardMinResolution;
	std::uint32_t MaxCardResolution = KSurfaceCardMaxResolution;
	/// @brief `true` = the far-field rule (constant resolution), `false` = the perspective rule.
	bool          bFarField = false;
	float         FarFieldCardTexelDensity = 0.5f;
};

static_assert(std::is_trivially_copyable_v<FSurfaceCardResolutionParams>,
	"the resolution tuning crosses the DLL boundary as a plain value");

/// @brief What the distance -> ResLevel mapping produced for ONE card (SC-02).
struct FSurfaceCardDistanceResolution
{
	std::uint32_t ResLevel = KSurfaceCardMaxResLevel; ///< clamped onto this plugin's `4..7` card ladder
	std::uint32_t SnappedResolution = KSurfaceCardMaxResolution; ///< `RoundUpPow2(trunc(MaxProjectedSize))`
	float         MaxProjectedSize = 0.0f; ///< texels the card asks for at this distance
	float         ViewerDistance = 0.0f;   ///< the distance actually used (`max(input, 100)`)
	/// @brief `distance < MaxDistanceFromCamera && SnappedResolution >= MinCardResolution`.
	bool          bVisible = true;
};

/// @brief SC-02: distance -> (ResLevel, visibility), ported from UE 5.6 Lumen.
///
/// Ported from UE 5.6: `Engine/Source/Runtime/Renderer/Private/Lumen/LumenSceneRendering.cpp:723-782`
/// (`FLumenSurfaceCacheUpdateMeshCardsTask::AnyThreadTask`):
///
///   `d = max(sqrt(dist^2), 100)`                               // never closer than 100 units
///   `MaxProjectedSize = min(TexelDensity * Extent * Scale / d, MaxTexelDensity * Extent)`
///   `bVisible         = d < MaxDistanceFromCamera && MaxSnappedRes >= MinCardResolution`
///   `MaxSnappedRes    = RoundUpToPowerOfTwo(min(trunc(MaxProjectedSize), CardMaxResolution))`
///   `ResLevel         = FloorLog2(max(MaxSnappedRes, MinCardResolution))`
///
/// The `max(..., 100)` floor is what makes a card under the camera's nose stop asking for more texels
/// than its own extent allows; the `MaxTexelDensity * Extent` term is what stops the near field from
/// demanding an absurd `1/d` resolution at `d -> 0`.
///
/// @param ViewerDistance Distance from the nearest view origin to the card's world OBB (world units).
/// @param MaxCardExtent  `max(Extent.X, Extent.Y)` of the card's WORLD OBB (world units).
[[nodiscard]] inline FSurfaceCardDistanceResolution ComputeCardDistanceResolution(float ViewerDistance,
	float MaxCardExtent, const FSurfaceCardResolutionParams& Params) noexcept
{
	FSurfaceCardDistanceResolution Result;
	const float Distance = (std::max)(std::isfinite(ViewerDistance) ? ViewerDistance : 0.0f, 100.0f);
	const float Extent   = (std::max)(MaxCardExtent, 1.0e-4f);
	const float Scale    = (Params.ResolutionScale > 0.0f) ? Params.ResolutionScale : 1.0f;
	const float MinEdge  = static_cast<float>((Params.MinCardResolution == 0u)
			? KSurfaceCardMinResolution
			: Params.MinCardResolution);
	const float MaxEdge  = static_cast<float>((Params.MaxCardResolution == 0u)
			? KSurfaceCardMaxResolution
			: (std::min)(Params.MaxCardResolution, KSurfaceCardMaxResolution));

	if (Params.bFarField)
	{
		Result.MaxProjectedSize = Params.FarFieldCardTexelDensity * Extent * Scale;
	}
	else
	{
		const float Perspective = Params.TexelDensityScale * Extent * Scale / Distance;
		const float DensityCap  = Params.MaxTexelDensity * Extent;
		Result.MaxProjectedSize = (std::min)(Perspective, DensityCap);
	}
	Result.ViewerDistance = Distance;

	// `trunc` first, then the pow2 snap: exactly UE's `RoundUpToPowerOfTwo(Min(TruncToInt(..), CardMax))`.
	const float  Truncated = (Result.MaxProjectedSize > 0.0f) ? std::floor(Result.MaxProjectedSize) : 0.0f;
	std::uint32_t Snapped  = 1u;
	const std::uint32_t Wanted = (Truncated >= MaxEdge)
		? static_cast<std::uint32_t>(MaxEdge)
		: static_cast<std::uint32_t>((std::max)(0.0f, Truncated));
	while (Snapped < Wanted && Snapped < KSurfaceCardMaxResolution)
	{
		Snapped <<= 1u;
	}
	Result.SnappedResolution = (std::min)(Snapped, KSurfaceCardMaxResolution);
	Result.bVisible = (Distance < Params.MaxDistanceFromCamera)
		&& (static_cast<float>(Result.SnappedResolution) >= MinEdge);

	std::uint32_t Level = SurfaceCardFloorLog2((std::max)(Result.SnappedResolution, 1u));
	Level = (std::max)(KSurfaceCardMinResLevel, (std::min)(Level, KSurfaceCardMaxResLevel));
	Result.ResLevel = Level;
	return Result;
}

/// @brief SC-02: the anti-thrash priority of a RESIZE request (smaller = handled first).
///
/// Ported from UE 5.6: `Engine/Source/Runtime/Renderer/Private/Lumen/LumenSceneRendering.cpp:762-770`
/// ("Make reallocation less important than capturing new cards"):
///
///   `if (current != desired) priority += (1 - clamp((|delta| + 1) / 3, 0, 1)) * 2500;`
///
/// The penalty is largest for a ONE-level change (`delta == 0` after the first resize: `|0|+1)/3`
/// clamps to `0.33`, so `1 - 0.33 = 0.66` of 2500) and shrinks to `0` for a THREE-or-more-level jump,
/// which is exactly the hysteresis band that stops a card sitting on a distance boundary from
/// reallocating every frame.
[[nodiscard]] inline float ComputeCardAllocationPriority(float ViewerDistance,
	std::uint32_t CurrentResLevel, std::uint32_t DesiredResLevel,
	const FSurfaceCardResolutionParams& Params) noexcept
{
	float Priority = std::isfinite(ViewerDistance) ? ViewerDistance : 0.0f;
	if (CurrentResLevel != DesiredResLevel)
	{
		const std::int32_t Delta = static_cast<std::int32_t>(CurrentResLevel)
			- static_cast<std::int32_t>(DesiredResLevel);
		const float AbsDelta = static_cast<float>((Delta < 0) ? -Delta : Delta);
		const float Band = (std::max)(0.0f, (std::min)((AbsDelta + 1.0f) / 3.0f, 1.0f));
		Priority += (1.0f - Band) * Params.ReallocationPenaltyDistance;
	}
	return Priority;
}

/// @brief Number of exponential distance buckets a residency budget is truncated by (`16`).
inline constexpr std::uint32_t KSurfaceCacheDistanceBucketCount = 16;

/// @brief SC-02: `Lumen::GetMeshCardDistanceBin` -- `min(FloorLog2(max(1, d - 1000)), 15)`.
///
/// Ported from UE 5.6 `Engine/Source/Runtime/Renderer/Private/Lumen/Lumen.cpp:249-254`. The
/// `- 1000` is UE's near-field bias (everything closer than 1000 units lands in bucket 0), and the
/// exponent makes the buckets wide in the far field, which is where the budget matters.
[[nodiscard]] inline std::uint32_t ComputeCardDistanceBucket(float Distance) noexcept
{
	const float Shifted = (std::isfinite(Distance) ? Distance : 0.0f) - 1000.0f;
	const std::uint32_t Capped = (Shifted <= 1.0f) ? 1u : static_cast<std::uint32_t>(Shifted);
	return (std::min)(SurfaceCardFloorLog2(Capped), KSurfaceCacheDistanceBucketCount - 1u);
}

/// @brief SC-09: the mip level a CONE of a given half-angle needs, ported from UE 5.6 Lumen.
///
/// Ported from UE 5.6: `Engine/Shaders/Private/Lumen/LumenRadianceCacheInterpolation.ush:383-390`:
///
///   `NumTexels = sqrt(1 - cos(ConeHalfAngle)) * Resolution`
///   `Mip       = clamp(log2(NumTexels), 0, MaxMip)`
///
/// The `sqrt(1 - cos)` is the chord of the cone's half angle: a cone that covers `N` texels of a
/// `Resolution`-texel card wants the mip whose texel is that large, which is what turns "sample this
/// card with a roughness cone" into one mip selection instead of a hand-tuned blur radius.
///
/// @param ConeHalfAngleCosine `cos` of the cone's half angle (`1` = a single ray, `<= -1` = hemisphere).
/// @param Resolution          The card's tile edge in texels.
/// @param MaxMip              The coarsest level the card actually has (a page has only level 0 here).
[[nodiscard]] inline float ComputeCardConeMipLevel(float ConeHalfAngleCosine, std::uint32_t Resolution,
	std::uint32_t MaxMip = 0u) noexcept
{
	const float Cosine = (std::max)(-1.0f, (std::min)(std::isfinite(ConeHalfAngleCosine)
			? ConeHalfAngleCosine : 1.0f, 1.0f));
	const float SolidSpan = std::sqrt((std::max)(0.0f, 1.0f - Cosine));
	const float Edge      = static_cast<float>((Resolution == 0u) ? 1u : Resolution);
	const float NumTexels = SolidSpan * Edge;
	float Mip = (NumTexels > 1.0e-6f) ? std::log2(NumTexels) : 0.0f;
	if (!std::isfinite(Mip))
	{
		Mip = 0.0f;
	}
	return (std::max)(0.0f, (std::min)(Mip, static_cast<float>(MaxMip)));
}

/// @brief SC-09: the atlas UV of a card's tile sampled as a CONTINUOUS (bilinear) coordinate.
///
/// Declared OUT OF LINE, after `FSurfaceCacheTexelRect` (see below): the function needs the rect's members,
/// and this header keeps its "pure constants first, value types second, helper functions third" order.
struct FSurfaceCacheTexelRect;

[[nodiscard]] inline FVec2 ComputeCardVirtualPageUv(const FSurfaceCacheTexelRect& Tile, float U, float V,
	float AtlasSize) noexcept;

/// @brief The outward normal of `Direction` (`+X / -X / +Y / -Y / +Z / -Z`).
[[nodiscard]] constexpr FVec3 GetCardDirectionNormal(ESurfaceCardDirection Direction) noexcept
{
	switch (Direction)
	{
	case ESurfaceCardDirection::PositiveX: return FVec3{ 1.0f, 0.0f, 0.0f };
	case ESurfaceCardDirection::NegativeX: return FVec3{ -1.0f, 0.0f, 0.0f };
	case ESurfaceCardDirection::PositiveY: return FVec3{ 0.0f, 1.0f, 0.0f };
	case ESurfaceCardDirection::NegativeY: return FVec3{ 0.0f, -1.0f, 0.0f };
	case ESurfaceCardDirection::PositiveZ: return FVec3{ 0.0f, 0.0f, 1.0f };
	case ESurfaceCardDirection::NegativeZ: return FVec3{ 0.0f, 0.0f, -1.0f };
	}
	return FVec3{ 0.0f, 0.0f, 1.0f };
}

/// @brief The orthonormal basis of a card: `AxisX x AxisY == AxisZ == Direction's normal`.
///
/// A right-handed basis is what lets the shader project with two dots and one cross product, and it is
/// what makes `u` increase to the "right" when the card is looked at from OUTSIDE the object.
constexpr void GetCardDirectionBasis(ESurfaceCardDirection Direction, FVec3& OutAxisX,
	FVec3& OutAxisY, FVec3& OutAxisZ) noexcept
{
	switch (Direction)
	{
	case ESurfaceCardDirection::PositiveX:
		OutAxisX = FVec3{ 0.0f, 0.0f, -1.0f };
		OutAxisY = FVec3{ 0.0f, 1.0f, 0.0f };
		OutAxisZ = FVec3{ 1.0f, 0.0f, 0.0f };
		return;
	case ESurfaceCardDirection::NegativeX:
		OutAxisX = FVec3{ 0.0f, 0.0f, 1.0f };
		OutAxisY = FVec3{ 0.0f, 1.0f, 0.0f };
		OutAxisZ = FVec3{ -1.0f, 0.0f, 0.0f };
		return;
	case ESurfaceCardDirection::PositiveY:
		OutAxisX = FVec3{ 1.0f, 0.0f, 0.0f };
		OutAxisY = FVec3{ 0.0f, 0.0f, -1.0f };
		OutAxisZ = FVec3{ 0.0f, 1.0f, 0.0f };
		return;
	case ESurfaceCardDirection::NegativeY:
		OutAxisX = FVec3{ 1.0f, 0.0f, 0.0f };
		OutAxisY = FVec3{ 0.0f, 0.0f, 1.0f };
		OutAxisZ = FVec3{ 0.0f, -1.0f, 0.0f };
		return;
	case ESurfaceCardDirection::PositiveZ:
		OutAxisX = FVec3{ 1.0f, 0.0f, 0.0f };
		OutAxisY = FVec3{ 0.0f, 1.0f, 0.0f };
		OutAxisZ = FVec3{ 0.0f, 0.0f, 1.0f };
		return;
	case ESurfaceCardDirection::NegativeZ:
		OutAxisX = FVec3{ -1.0f, 0.0f, 0.0f };
		OutAxisY = FVec3{ 0.0f, 1.0f, 0.0f };
		OutAxisZ = FVec3{ 0.0f, 0.0f, -1.0f };
		return;
	}
}

/// @brief One axis-aligned orthographic mesh card (a plain value: it crosses the DLL boundary).
///
/// Space contract: everything is in the OBJECT's local space (the plan's `LocalCenter` / `LocalExtent`),
/// so a caller that authored a card set for a mesh keeps using it under any rigid transform. A
/// world-space query transforms its position / normal with the object's inverse matrix first.
///
/// Depth contract: `localDepth = dot(P - LocalCenter, AxisZ) / LocalExtent.Z * 0.5 + 0.5`, i.e. `0` is
/// the innermost surface along the card normal and `1` the outermost (front-most). The captured depth
/// atlas stores the FRONT-MOST surface, which is exactly what the shader compares against.
struct FMeshCardDesc
{
	FVec3         LocalCenter{ 0.0f, 0.0f, 0.0f };      ///< centre of the projected rectangle
	FVec3         LocalExtent{ 1.0f, 1.0f, 1.0f };      ///< half extents along AxisX / AxisY / AxisZ
	FVec3         AxisX{ 1.0f, 0.0f, 0.0f };            ///< card +u axis (unit)
	FVec3         AxisY{ 0.0f, 1.0f, 0.0f };            ///< card +v axis (unit)
	FVec3         AxisZ{ 0.0f, 0.0f, 1.0f };            ///< outward normal (unit)
	ESurfaceCardDirection Direction = ESurfaceCardDirection::PositiveZ; ///< which of the six faces
	std::uint32_t ResolutionX = KSurfaceCardMinResolution; ///< atlas rect edge along u (`16..128`, 2^n)
	std::uint32_t ResolutionY = KSurfaceCardMinResolution; ///< atlas rect edge along v (`16..128`, 2^n)
	float         ProjectedArea  = 0.0f; ///< `4 * Extent.X * Extent.Y` (world units^2)
	float         FacingWeight   = 0.0f; ///< `sum(|dot(n, AxisZ)| * triangleArea)` over facing triangles
	std::uint32_t TriangleCount  = 0;    ///< facing triangles that contributed to this card

	/// @brief The outward normal (`AxisZ`, normalized).
	[[nodiscard]] FVec3 GetNormal() const noexcept
	{
		const FVec3 Normal = AxisZ.Normalized();
		return (Normal.LengthSq() > 0.0f) ? Normal : FVec3{ 0.0f, 0.0f, 1.0f };
	}

	/// @brief `true` when the rect / extent / resolution are self-consistent.
	[[nodiscard]] bool IsValid() const noexcept
	{
		if (!(LocalExtent.X > 0.0f) || !(LocalExtent.Y > 0.0f) || !(LocalExtent.Z > 0.0f))
		{
			return false;
		}
		if (ResolutionX < KSurfaceCardMinResolution || ResolutionY < KSurfaceCardMinResolution
			|| ResolutionX > KSurfaceCardMaxResolution || ResolutionY > KSurfaceCardMaxResolution)
		{
			return false;
		}
		return ((ResolutionX & (ResolutionX - 1u)) == 0u) && ((ResolutionY & (ResolutionY - 1u)) == 0u);
	}

	/// @brief Projects a LOCAL position into the card: `u/v` in `[-1, 1]`, `Depth01` in `[0, 1]`.
	[[nodiscard]] bool ProjectLocalPosition(const FVec3& LocalPos, float& OutU, float& OutV,
		float& OutDepth01) const noexcept
	{
		if (!IsValid())
		{
			OutU = 0.0f;
			OutV = 0.0f;
			OutDepth01 = 0.0f;
			return false;
		}
		const FVec3 Offset = LocalPos - LocalCenter;
		const FVec3 NX     = AxisX.Normalized();
		const FVec3 NY     = AxisY.Normalized();
		const FVec3 NZ     = AxisZ.Normalized();
		OutU = Offset.Dot(NX) / LocalExtent.X;
		OutV = Offset.Dot(NY) / LocalExtent.Y;
		const float Along = Offset.Dot(NZ) / LocalExtent.Z;
		OutDepth01 = (std::max)(0.0f, (std::min)(Along * 0.5f + 0.5f, 1.0f));
		return true;
	}
};

static_assert(std::is_trivially_copyable_v<FMeshCardDesc>,
	"a mesh card crosses the DLL boundary as a plain value");

/// @brief What `BuildMeshCards` projects: a triangle soup (or a bare AABB) plus the resolution ceiling.
///
/// `Positions` / `Indices` are BORROWED spans, so a caller projects straight out of an imported mesh
/// with zero copies. `Indices` empty means "no triangles": every one of the six directions is then
/// generated from the AABB (the closed-box fallback), which is exactly what a capture-less primitive
/// wants. `Normals` optional: when it is supplied the facing test uses the smooth normals, otherwise
/// the geometric (winding-derived) normal is used.
struct FMeshCardBuildDesc
{
	std::span<const FVec3>         Positions;
	std::span<const FVec3>         Normals;
	std::span<const std::uint32_t> Indices;
	FVec3                          LocalBoundsMin{ -1.0f, -1.0f, -1.0f };
	FVec3                          LocalBoundsMax{ 1.0f, 1.0f, 1.0f };
	std::uint32_t                  MaxResolution = KSurfaceCardMaxResolution;
	/// @brief A direction whose facing weight (area) is at or below this is DROPPED (`0` = any facing).
	float                          MinFacingArea = 1.0e-4f;
	/// @brief SC-11: allow SEVERAL cards to share one direction (concave / L-shaped assets).
	///
	/// `false` (the default) is the W0 contract: one card per direction, dropped when nothing faces it.
	/// `true` enables the ported UE voxel clustering (`MeshCardRepresentationUtilities.cpp:578-666`,
	/// `BuildSurfelClusters`) plus its near-plane slicing, which splits one direction into several cards
	/// at different depths -- that is what stops an L-shaped object's card from bridging its own concave
	/// notch and leaking light across it. It is opt-in because a caller that indexes its cards by
	/// direction (and every W0 regression) assumes `Direction == card index`.
	bool                           bMultiCardPerDirection = false;
	/// @brief SC-11: treat the mesh as two-sided (foliage / cloth / flags).
	///
	/// UE branches on `bMostlyTwoSided` and falls back to a box projection; Maho does the equivalent by
	/// admitting a triangle whose normal points AWAY from the card (`|dot(n, AxisZ)|` instead of
	/// `dot(n, AxisZ)`), so a single-sided plane viewed from behind still produces a card instead of
	/// disappearing. `false` keeps the one-sided `dot > 0` test every existing asset relies on.
	bool                           bTwoSided     = false;
	/// @brief SC-11: the hard ceiling on cards this build may emit (`0` = `KSurfaceCacheMaxCards`).
	std::uint32_t                  MaxCards      = KSurfaceCacheMaxCards;
	const char*                    DebugName     = nullptr;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The 2D binary-buddy atlas (CPU value type: allocate / free / coalesce / LRU)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief A square sub-rectangle of the physical atlas, in TEXELS.
struct FAtlasRect
{
	std::uint32_t X    = 0;
	std::uint32_t Y    = 0;
	std::uint32_t Size = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return Size != 0u;
	}

	[[nodiscard]] constexpr std::uint32_t MaxX() const noexcept
	{
		return X + Size;
	}

	[[nodiscard]] constexpr std::uint32_t MaxY() const noexcept
	{
		return Y + Size;
	}

	[[nodiscard]] constexpr bool Contains(std::uint32_t PointX, std::uint32_t PointY) const noexcept
	{
		return PointX >= X && PointX < MaxX() && PointY >= Y && PointY < MaxY();
	}

	/// @brief `true` when the two rects share at least one texel (edge contact is NOT an overlap).
	[[nodiscard]] constexpr bool Overlaps(const FAtlasRect& Rhs) const noexcept
	{
		if (!IsValid() || !Rhs.IsValid())
		{
			return false;
		}
		return X < Rhs.MaxX() && Rhs.X < MaxX() && Y < Rhs.MaxY() && Rhs.Y < MaxY();
	}

	[[nodiscard]] constexpr bool operator==(const FAtlasRect&) const noexcept = default;
};

/// @brief One live allocation (the buddy allocator's LRU ledger).
struct FAtlasAllocation
{
	FAtlasRect    Rect{};
	std::uint64_t Age = 0; ///< LRU stamp: the SMALLEST age is the least recently used block
};

/// @brief What the buddy atlas reports after any sequence of allocate / free operations.
struct FBinaryBuddyAtlasStats
{
	std::uint32_t RootSize      = 0; ///< the physical atlas edge in texels
	std::uint32_t MinBlockSize  = 0; ///< the smallest allocatable edge
	std::uint32_t LevelCount    = 0; ///< `log2(Root / MinBlock) + 1`
	std::uint32_t TotalPixels   = 0;
	std::uint32_t AllocatedPixels = 0;
	std::uint32_t FreePixels    = 0;
	std::uint32_t AllocatedBlocks = 0;
	/// @brief Number of MAXIMAL free blocks (a merged pair counts once: that is the point).
	std::uint32_t FreeBlocks    = 0;
	std::uint32_t LargestFreeBlock  = 0;
	std::uint32_t SmallestFreeBlock = 0;
	/// @brief `100 * (1 - LargestFree / FreePixels)`: `0` means "no fragmentation at all".
	float         FragmentationPercent = 0.0f;
	/// @brief `FreeBlocks == 1` and that block is the whole atlas: every byte merged back.
	bool          bMergedToRoot = false;
};

/// @brief A variable-size 2D binary-buddy / quadtree allocator over ONE fixed square atlas.
///
/// The buddy invariant is what makes "free everything, get the root back" true rather than hopeful: a
/// block is a node of the quadtree, and freeing coalesces a node the moment ALL FOUR of its quadrants
/// are free, recursively. Repeated allocate / free cycles therefore cannot leave a scar behind — the
/// fragmentation statistic reaches exactly `0` when the last block is returned.
///
/// It is a plain value type with inline methods (like `FSparseVoxelVolume`), so a caller can drive it
/// with no device and no plugin at all; the plugin simply owns one instance per initialized cache.
class FBinaryBuddyAtlas
{
public:
	/// @brief `Root` and `MinBlock` are both rounded UP to powers of two; `Root` is clamped to `[16, 4096]`.
	void Initialize(std::uint32_t Root, std::uint32_t MinBlock)
	{
		RootSize     = NextPowerOfTwo((std::max)(16u, (std::min)(Root, 4096u)));
		MinBlockSize = NextPowerOfTwo((std::max)(16u, (std::min)(MinBlock, RootSize)));
		LevelCount   = 1u;
		for (std::uint32_t Size = RootSize; Size > MinBlockSize; Size >>= 1u)
		{
			++LevelCount;
		}
		FreeFlags.assign(LevelCount, {});
		for (std::uint32_t Level = 0; Level < LevelCount; ++Level)
		{
			const std::uint32_t PerAxis = 1u << Level;
			FreeFlags[Level].assign(static_cast<std::size_t>(PerAxis) * PerAxis, std::uint8_t{ 0 });
		}
		FreeFlags[0][0] = 1u;
		Allocations.clear();
	}

	/// @brief Returns every block to the root (an `Initialize` with the same shape, no realloc storm).
	void Reset()
	{
		for (std::vector<std::uint8_t>& Level : FreeFlags)
		{
			std::fill(Level.begin(), Level.end(), std::uint8_t{ 0 });
		}
		if (!FreeFlags.empty() && !FreeFlags[0].empty())
		{
			FreeFlags[0][0] = 1u;
		}
		Allocations.clear();
	}

	[[nodiscard]] bool IsInitialized() const noexcept
	{
		return RootSize != 0u && !FreeFlags.empty();
	}

	[[nodiscard]] std::uint32_t GetRootSize() const noexcept
	{
		return RootSize;
	}

	[[nodiscard]] std::uint32_t GetMinBlockSize() const noexcept
	{
		return MinBlockSize;
	}

	/// @brief Allocates one square block of `Size` texels (rounded UP to the next buddy level).
	///
	/// The search is a deterministic lowest-index scan: the same sequence of requests always produces
	/// the same layout, which is what lets a regression assert on geometry instead of on a hash.
	[[nodiscard]] bool Allocate(std::uint32_t Size, FAtlasRect& OutRect, std::uint64_t Age = 0)
	{
		OutRect = FAtlasRect{};
		if (!IsInitialized())
		{
			return false;
		}
		const std::uint32_t Wanted = NextPowerOfTwo((std::max)(MinBlockSize,
			(std::min)(Size, RootSize)));
		const std::uint32_t Target = LevelOf(Wanted);

		std::uint32_t FoundLevel = 0xFFFFFFFFu;
		std::uint32_t FoundIndex = 0u;
		for (std::uint32_t Level = Target + 1u; Level > 0u; --Level)
		{
			const std::uint32_t Candidate = Level - 1u;
			const std::uint32_t Index     = FindFreeBlock(Candidate);
			if (Index != KSurfaceCacheInvalidIndex)
			{
				FoundLevel = Candidate;
				FoundIndex = Index;
				break;
			}
		}
		if (FoundLevel == 0xFFFFFFFFu)
		{
			return false;
		}

		// Split down to the target level, always descending into the node's first quadrant and freeing the
		// other three. The child indices are the QUADTREE mapping `(bx, by) -> (2bx + dx, 2by + dy)`: a
		// linear `Index * 2` heap mapping would address a strip instead of a square, which silently makes
		// three quarters of the atlas unreachable.
		std::uint32_t Level = FoundLevel;
		std::uint32_t Index = FoundIndex;
		while (Level < Target)
		{
			FreeFlags[Level][Index] = 0u;
			std::uint32_t Children[4] = { 0u, 0u, 0u, 0u };
			ChildIndices(Level, Index, Children);
			for (const std::uint32_t Child : Children)
			{
				FreeFlags[Level + 1u][Child] = 1u;
			}
			Index = Children[0];
			++Level;
		}
		FreeFlags[Level][Index] = 0u;

		OutRect = RectOf(Level, Index);
		FAtlasAllocation Allocation;
		Allocation.Rect = OutRect;
		Allocation.Age  = Age;
		Allocations.push_back(Allocation);
		return true;
	}

	/// @brief Frees the block at `Rect` and coalesces every buddy pair it completes.
	///
	/// A rect that was never allocated (or was already freed) is refused instead of corrupting the tree:
	/// the ledger is the authority, so a double free is a `false`, never a silently free block.
	[[nodiscard]] bool Free(const FAtlasRect& Rect)
	{
		if (!IsInitialized() || !Rect.IsValid() || Rect.Size > RootSize)
		{
			return false;
		}
		const std::uint32_t Level = LevelOf(Rect.Size);
		if (Level >= LevelCount || (RootSize >> Level) != Rect.Size)
		{
			return false; // not a power-of-two buddy block: refuse rather than truncate
		}
		const std::uint32_t PerAxis = 1u << Level;
		const std::uint32_t BlockX  = Rect.X / Rect.Size;
		const std::uint32_t BlockY  = Rect.Y / Rect.Size;
		if (BlockX >= PerAxis || BlockY >= PerAxis || Rect.X % Rect.Size != 0u
			|| Rect.Y % Rect.Size != 0u)
		{
			return false;
		}
		const std::uint32_t Index = BlockY * PerAxis + BlockX;
		if (FreeFlags[Level][Index] != 0u)
		{
			return false; // already free
		}
		bool bLive = false;
		for (std::size_t Cursor = 0; Cursor < Allocations.size(); ++Cursor)
		{
			if (Allocations[Cursor].Rect == Rect)
			{
				Allocations.erase(Allocations.begin() + static_cast<std::ptrdiff_t>(Cursor));
				bLive = true;
				break;
			}
		}
		if (!bLive)
		{
			return false; // never allocated here (kept the ledger the single source of truth)
		}

		std::uint32_t MergeLevel = Level;
		std::uint32_t MergeIndex = Index;
		FreeFlags[MergeLevel][MergeIndex] = 1u;
		while (MergeLevel > 0u)
		{
			// A node is dissolved only when ALL FOUR of its quadrants are free: a 2D buddy pair alone
			// cannot form a larger square, so coalescing has to be the quadtree rule.
			std::uint32_t Quadrants[4] = { 0u, 0u, 0u, 0u };
			SiblingQuadrants(MergeLevel, MergeIndex, Quadrants);
			bool bAllFree = true;
			for (const std::uint32_t Quadrant : Quadrants)
			{
				bAllFree = bAllFree && (FreeFlags[MergeLevel][Quadrant] != 0u);
			}
			if (!bAllFree)
			{
				break;
			}
			for (const std::uint32_t Quadrant : Quadrants)
			{
				FreeFlags[MergeLevel][Quadrant] = 0u;
			}
			const std::uint32_t ParentLevel = MergeLevel - 1u;
			const std::uint32_t Parent      = ParentIndex(MergeLevel, MergeIndex);
			FreeFlags[ParentLevel][Parent] = 1u;
			MergeIndex = Parent;
			MergeLevel = ParentLevel;
		}
		return true;
	}

	/// @brief Stamps a live block with a new LRU age (`true` when the block is live).
	[[nodiscard]] bool Touch(const FAtlasRect& Rect, std::uint64_t Age)
	{
		for (FAtlasAllocation& Allocation : Allocations)
		{
			if (Allocation.Rect == Rect)
			{
				Allocation.Age = Age;
				return true;
			}
		}
		return false;
	}

	/// @brief Frees the LEAST recently used block and hands it back (`false` when nothing is live).
	///
	/// The tie-break is the lowest allocation index, so an eviction sweep is deterministic too.
	[[nodiscard]] bool EvictLeastRecentlyUsed(FAtlasRect& OutRect, std::uint64_t& OutAge)
	{
		OutRect = FAtlasRect{};
		OutAge  = 0;
		if (Allocations.empty())
		{
			return false;
		}
		std::size_t Victim = 0;
		for (std::size_t Index = 1; Index < Allocations.size(); ++Index)
		{
			if (Allocations[Index].Age < Allocations[Victim].Age)
			{
				Victim = Index;
			}
		}
		const FAtlasAllocation Chosen = Allocations[Victim];
		OutRect = Chosen.Rect;
		OutAge  = Chosen.Age;
		return Free(Chosen.Rect);
	}

	/// @brief The live allocations, oldest-first in insertion order.
	[[nodiscard]] const std::vector<FAtlasAllocation>& GetLiveAllocations() const noexcept
	{
		return Allocations;
	}

	/// @brief Recomputes every statistic from the tree (never from a running counter).
	[[nodiscard]] FBinaryBuddyAtlasStats GetStats() const noexcept
	{
		FBinaryBuddyAtlasStats Stats;
		Stats.RootSize     = RootSize;
		Stats.MinBlockSize = MinBlockSize;
		Stats.LevelCount   = LevelCount;
		Stats.TotalPixels  = RootSize * RootSize;

		for (const FAtlasAllocation& Allocation : Allocations)
		{
			Stats.AllocatedPixels += Allocation.Rect.Size * Allocation.Rect.Size;
			++Stats.AllocatedBlocks;
		}

		std::uint32_t Largest  = 0u;
		std::uint32_t Smallest = 0xFFFFFFFFu;
		for (std::uint32_t Level = 0; Level < LevelCount; ++Level)
		{
			const std::uint32_t BlockEdge = RootSize >> Level;
			const std::uint32_t PerAxis   = 1u << Level;
			for (std::uint32_t Index = 0; Index < PerAxis * PerAxis; ++Index)
			{
				if (FreeFlags[Level][Index] == 0u)
				{
					continue;
				}
				// Only a MAXIMAL free block counts: a free quadrant of a free parent is part of it.
				if (Level > 0u && FreeFlags[Level - 1u][ParentIndex(Level, Index)] != 0u)
				{
					continue;
				}
				++Stats.FreeBlocks;
				Stats.FreePixels += BlockEdge * BlockEdge;
				Largest  = (std::max)(Largest, BlockEdge);
				Smallest = (std::min)(Smallest, BlockEdge);
			}
		}
		Stats.LargestFreeBlock  = Largest;
		Stats.SmallestFreeBlock = (Smallest == 0xFFFFFFFFu) ? 0u : Smallest;
		Stats.FragmentationPercent = (Stats.FreePixels > 0u)
			? 100.0f * (1.0f - static_cast<float>(Largest) * static_cast<float>(Largest)
						  / static_cast<float>(Stats.FreePixels))
			: 0.0f;
		Stats.bMergedToRoot = (Stats.FreeBlocks == 1u && Largest == RootSize);
		return Stats;
	}

	/// @brief `true` when no two live blocks overlap and every one lies inside the atlas.
	[[nodiscard]] bool IsLayoutSound() const noexcept
	{
		for (std::size_t Left = 0; Left < Allocations.size(); ++Left)
		{
			const FAtlasRect& A = Allocations[Left].Rect;
			if (!A.IsValid() || A.MaxX() > RootSize || A.MaxY() > RootSize)
			{
				return false;
			}
			for (std::size_t Right = Left + 1u; Right < Allocations.size(); ++Right)
			{
				if (A.Overlaps(Allocations[Right].Rect))
				{
					return false;
				}
			}
		}
		return true;
	}

private:
	/// @brief The four quadrant children of node `(Level, Index)`, in `(dx, dy)` row-major order.
	static void ChildIndices(std::uint32_t Level, std::uint32_t Index,
		std::uint32_t (&Out)[4]) noexcept
	{
		const std::uint32_t PerAxis      = 1u << Level;
		const std::uint32_t BlockX       = Index % PerAxis;
		const std::uint32_t BlockY       = Index / PerAxis;
		const std::uint32_t ChildPerAxis = PerAxis * 2u;
		Out[0] = (BlockY * 2u + 0u) * ChildPerAxis + (BlockX * 2u + 0u);
		Out[1] = (BlockY * 2u + 0u) * ChildPerAxis + (BlockX * 2u + 1u);
		Out[2] = (BlockY * 2u + 1u) * ChildPerAxis + (BlockX * 2u + 0u);
		Out[3] = (BlockY * 2u + 1u) * ChildPerAxis + (BlockX * 2u + 1u);
	}

	/// @brief The four quadrants that share `Index`'s parent at `Level` (the node itself included).
	static void SiblingQuadrants(std::uint32_t Level, std::uint32_t Index,
		std::uint32_t (&Out)[4]) noexcept
	{
		const std::uint32_t PerAxis = 1u << Level;
		const std::uint32_t ParentX = (Index % PerAxis) / 2u;
		const std::uint32_t ParentY = (Index / PerAxis) / 2u;
		Out[0] = (ParentY * 2u + 0u) * PerAxis + (ParentX * 2u + 0u);
		Out[1] = (ParentY * 2u + 0u) * PerAxis + (ParentX * 2u + 1u);
		Out[2] = (ParentY * 2u + 1u) * PerAxis + (ParentX * 2u + 0u);
		Out[3] = (ParentY * 2u + 1u) * PerAxis + (ParentX * 2u + 1u);
	}

	/// @brief The parent node of `(Level, Index)` (`Level` must be `> 0`).
	[[nodiscard]] static std::uint32_t ParentIndex(std::uint32_t Level, std::uint32_t Index) noexcept
	{
		const std::uint32_t PerAxis       = 1u << Level;
		const std::uint32_t ParentPerAxis = 1u << (Level - 1u);
		return ((Index / PerAxis) / 2u) * ParentPerAxis + ((Index % PerAxis) / 2u);
	}

	/// @brief Rounds `Value` UP to the next power of two (`1` -> `1`).
	[[nodiscard]] static std::uint32_t NextPowerOfTwo(std::uint32_t Value) noexcept
	{
		std::uint32_t Result = 1u;
		while (Result < Value && Result < (1u << 30))
		{
			Result <<= 1u;
		}
		return Result;
	}

	/// @brief Buddy level whose block edge equals `Size` (`Size` must be a power of two <= Root).
	[[nodiscard]] std::uint32_t LevelOf(std::uint32_t Size) const noexcept
	{
		std::uint32_t Level = 0u;
		std::uint32_t Edge  = RootSize;
		while (Edge > Size && Level + 1u < LevelCount)
		{
			Edge >>= 1u;
			++Level;
		}
		return Level;
	}

	/// @brief Lowest free block index at `Level`, or `KSurfaceCacheInvalidIndex`.
	[[nodiscard]] std::uint32_t FindFreeBlock(std::uint32_t Level) const noexcept
	{
		if (Level >= LevelCount)
		{
			return KSurfaceCacheInvalidIndex;
		}
		const std::vector<std::uint8_t>& Flags = FreeFlags[Level];
		for (std::size_t Index = 0; Index < Flags.size(); ++Index)
		{
			if (Flags[Index] != 0u)
			{
				return static_cast<std::uint32_t>(Index);
			}
		}
		return KSurfaceCacheInvalidIndex;
	}

	/// @brief The rect of block `Index` at `Level`.
	[[nodiscard]] FAtlasRect RectOf(std::uint32_t Level, std::uint32_t Index) const noexcept
	{
		const std::uint32_t Edge    = RootSize >> Level;
		const std::uint32_t PerAxis = 1u << Level;
		FAtlasRect          Rect;
		Rect.Size = Edge;
		Rect.X    = (Index % PerAxis) * Edge;
		Rect.Y    = (Index / PerAxis) * Edge;
		return Rect;
	}

	std::uint32_t                      RootSize     = 0;
	std::uint32_t                      MinBlockSize = 0;
	std::uint32_t                      LevelCount   = 0;
	std::vector<std::vector<std::uint8_t>> FreeFlags;
	std::vector<FAtlasAllocation>          Allocations;
};

static_assert(std::is_trivially_copyable_v<FAtlasRect> && std::is_trivially_copyable_v<FBinaryBuddyAtlasStats>,
	"the atlas value types cross the DLL boundary as plain values");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) Octahedral probe codec (DDGI base) with a mirrored 1-texel guard border
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Usable probe edge in texels (`8`: the octahedral map of one probe).
inline constexpr std::uint32_t KProbeOctahedralSize = 8;

/// @brief Guard border on EACH side of a probe (`1` texel: what a bilinear tap across the seam needs).
inline constexpr std::uint32_t KProbeGuardBorder = 1;

/// @brief Physical probe edge in texels (`8 + 2 * 1 == 10`).
inline constexpr std::uint32_t KProbePhysicalSize = KProbeOctahedralSize + 2u * KProbeGuardBorder;

static_assert(KProbePhysicalSize == 10u, "a probe is 8x8 usable texels plus a 1-texel mirrored border");

/// @brief Encodes a unit direction into the octahedral square (`X/Y` in `[-1, 1]`, `Z` is implied).
[[nodiscard]] inline FVec2 OctEncodeDirection(const FVec3& Direction) noexcept
{
	FVec3 Unit = Direction.Normalized();
	if (!(Unit.LengthSq() > 0.0f))
	{
		Unit = FVec3{ 0.0f, 0.0f, 1.0f };
	}
	const float AbsSum = std::fabs(Unit.X) + std::fabs(Unit.Y) + std::fabs(Unit.Z);
	const float Inv    = (AbsSum > 1.0e-8f) ? (1.0f / AbsSum) : 0.0f;
	float       X      = Unit.X * Inv;
	float       Y      = Unit.Y * Inv;
	if (Unit.Z < 0.0f)
	{
		// The four corner triangles are the lower hemisphere folded up: swap and mirror.
		const float SignX = (X >= 0.0f) ? 1.0f : -1.0f;
		const float SignY = (Y >= 0.0f) ? 1.0f : -1.0f;
		const float FixedX = (1.0f - std::fabs(Y)) * SignX;
		const float FixedY = (1.0f - std::fabs(X)) * SignY;
		X = FixedX;
		Y = FixedY;
	}
	return FVec2{ X, Y };
}

/// @brief Decodes an octahedral square point (`X/Y` in `[-1, 1]`) back to a unit direction.
[[nodiscard]] inline FVec3 OctDecodeDirection(const FVec2& Oct) noexcept
{
	float X = Oct.X;
	float Y = Oct.Y;
	float Z = 1.0f - std::fabs(X) - std::fabs(Y);
	if (Z < 0.0f)
	{
		const float SignX = (X >= 0.0f) ? 1.0f : -1.0f;
		const float SignY = (Y >= 0.0f) ? 1.0f : -1.0f;
		const float FixedX = (1.0f - std::fabs(Y)) * SignX;
		const float FixedY = (1.0f - std::fabs(X)) * SignY;
		X = FixedX;
		Y = FixedY;
	}
	const FVec3 Unit = FVec3{ X, Y, Z }.Normalized();
	return (Unit.LengthSq() > 0.0f) ? Unit : FVec3{ 0.0f, 0.0f, 1.0f };
}

/// @brief Continuous texel coordinate of a direction inside a `Size x Size` octahedral map.
///
/// `X/Y` land in `[0, Size]`; the texel that owns the direction is `floor()` of them, exactly like a
/// hardware `texture()` fetch. A direction on a seam therefore lands on an integer coordinate, which is
/// what makes the guard border the only thing a bilinear tap can read outside the usable square.
[[nodiscard]] inline FVec2 OctDirectionToTexel(const FVec3& Direction, std::uint32_t Size) noexcept
{
	const FVec2 Oct = OctEncodeDirection(Direction);
	const float Edge = static_cast<float>((Size == 0u) ? 1u : Size);
	return FVec2{ (Oct.X * 0.5f + 0.5f) * Edge, (Oct.Y * 0.5f + 0.5f) * Edge };
}

/// @brief The direction of the CENTRE of texel `(X, Y)` of a `Size x Size` octahedral map.
[[nodiscard]] inline FVec3 OctTexelToDirection(std::uint32_t X, std::uint32_t Y,
	std::uint32_t Size) noexcept
{
	const float Edge = static_cast<float>((Size == 0u) ? 1u : Size);
	const float U    = (static_cast<float>(X) + 0.5f) / Edge;
	const float V    = (static_cast<float>(Y) + 0.5f) / Edge;
	return OctDecodeDirection(FVec2{ U * 2.0f - 1.0f, V * 2.0f - 1.0f });
}

/// @brief A texel of the usable octahedral square.
struct FOctTexel
{
	std::uint32_t X = 0;
	std::uint32_t Y = 0;
};

/// @brief Folds an out-of-range octahedral texel back onto the usable square (the mirror guard).
///
/// The octahedral map's outer edge is a FOLD of the lower hemisphere, so the texel one step outside an
/// edge holds the value of the neighbouring column/row **flipped** (a diagonal mirror), which is what
/// makes a bilinear tap across the seam interpolate the adjacent face instead of clamping it. The
/// identities (all `Size`-flipped, all verified by `MahoSandbox`) are:
///
///   `Fold(-1, y)   == (0,        Size-1-y)`
///   `Fold(Size, y) == (Size-1,   Size-1-y)`
///   `Fold(x, -1)   == (Size-1-x, 0)`
///   `Fold(x, Size) == (Size-1-x, Size-1)`
///
/// @note The input range this is defined for is exactly the guard border plus the square
///       (`[-1, Size]` on both axes); anything further outside is clamped, never wrapped.
[[nodiscard]] inline FOctTexel OctFoldTexel(std::int32_t X, std::int32_t Y, std::uint32_t Size) noexcept
{
	const std::int32_t Edge = static_cast<std::int32_t>((Size == 0u) ? 1u : Size);
	if (X < 0)
	{
		X = -X - 1;
		Y = Edge - 1 - Y;
	}
	else if (X >= Edge)
	{
		X = 2 * Edge - 1 - X;
		Y = Edge - 1 - Y;
	}
	if (Y < 0)
	{
		Y = -Y - 1;
		X = Edge - 1 - X;
	}
	else if (Y >= Edge)
	{
		Y = 2 * Edge - 1 - Y;
		X = Edge - 1 - X;
	}
	FOctTexel Out;
	Out.X = static_cast<std::uint32_t>((X < 0) ? 0 : ((X >= Edge) ? Edge - 1 : X));
	Out.Y = static_cast<std::uint32_t>((Y < 0) ? 0 : ((Y >= Edge) ? Edge - 1 : Y));
	return Out;
}

/// @brief Fills a physical `(Size + 2)^2` probe from its `Size^2` usable interior, mirroring the border.
///
/// @param Interior `Size * Size` directions, X fastest (the usable texels).
/// @param OutPhysical `(Size + 2)^2` slots, X fastest (the guard border is written here too).
/// @return `false` on a size mismatch (nothing is written).
[[nodiscard]] inline bool OctFillProbeBorder(std::span<const FVec3> Interior, std::uint32_t Size,
	std::span<FVec3> OutPhysical) noexcept
{
	if (Size == 0u || Interior.size() != static_cast<std::size_t>(Size) * Size)
	{
		return false;
	}
	const std::uint32_t Physical = Size + 2u * KProbeGuardBorder;
	if (OutPhysical.size() != static_cast<std::size_t>(Physical) * Physical)
	{
		return false;
	}
	for (std::uint32_t Y = 0; Y < Physical; ++Y)
	{
		for (std::uint32_t X = 0; X < Physical; ++X)
		{
			const std::int32_t SourceX = static_cast<std::int32_t>(X) - static_cast<std::int32_t>(KProbeGuardBorder);
			const std::int32_t SourceY = static_cast<std::int32_t>(Y) - static_cast<std::int32_t>(KProbeGuardBorder);
			if (SourceX >= 0 && SourceY >= 0 && SourceX < static_cast<std::int32_t>(Size)
				&& SourceY < static_cast<std::int32_t>(Size))
			{
				OutPhysical[static_cast<std::size_t>(Y) * Physical + X] =
					Interior[static_cast<std::size_t>(SourceY) * Size + static_cast<std::uint32_t>(SourceX)];
				continue;
			}
			const FOctTexel Folded = OctFoldTexel(SourceX, SourceY, Size);
			OutPhysical[static_cast<std::size_t>(Y) * Physical + X] =
				Interior[static_cast<std::size_t>(Folded.Y) * Size + Folded.X];
		}
	}
	return true;
}

/// @brief The shape of one octahedral probe atlas (`ProbesX * Physical x ProbesY * Physical`).
///
/// Radiance and Mean/Variance depth live in the SAME probe layout (two atlases, one address), which is
/// what lets a Chebyshev depth test weight the radiance tap that produced it.
struct FProbeAtlasDesc
{
	std::uint32_t ProbesX = 4;  ///< probes along X
	std::uint32_t ProbesY = 2;  ///< probes along Y
	float         ProbeSpacing   = 1.0f; ///< world distance between two probes
	float         MaxRayDistance = 8.0f; ///< how far a probe traced its rays
	float         DepthSharpness = 50.0f; ///< Chebyshev exponent (higher = stricter leak rejection)
	bool          bChebyshevDepthTest = true;

	[[nodiscard]] std::uint32_t GetAtlasWidth() const noexcept
	{
		return (std::max)(1u, ProbesX) * KProbePhysicalSize;
	}

	[[nodiscard]] std::uint32_t GetAtlasHeight() const noexcept
	{
		return (std::max)(1u, ProbesY) * KProbePhysicalSize;
	}

	[[nodiscard]] FAtlasRect GetProbeRect(std::uint32_t ProbeX, std::uint32_t ProbeY) const noexcept
	{
		FAtlasRect Rect;
		Rect.X    = ProbeX * KProbePhysicalSize;
		Rect.Y    = ProbeY * KProbePhysicalSize;
		Rect.Size = KProbePhysicalSize;
		return Rect;
	}
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) Sky dome: the analytic radiance AND the 9-coefficient L2 spherical harmonic ambient term
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The analytic sky the cube bake and the SH bake are both generated from.
///
/// The dome is a QUADRATIC in `y` through the three colours the plan names (zenith / horizon / ground):
///
///   `Gradient(y) = Horizon + B*y + C*y^2`,  `B = (Zenith - Ground) / 2`,
///                                           `C = (Zenith + Ground) / 2 - Horizon`
///
/// which satisfies `Gradient(+1) == Zenith`, `Gradient(0) == Horizon`, `Gradient(-1) == Ground`. The
/// quadratic matters: `1`, `y` and `y^2` all live inside the L2 band, so the nine SH coefficients
/// reproduce the dome EXACTLY (up to quadrature error) — which turns the SH bake into a measurable
/// claim instead of a plausible-looking number.
struct FSkyDomeParams
{
	FVec3 ZenithColor{ 0.32f, 0.52f, 0.95f };
	FVec3 HorizonColor{ 0.78f, 0.84f, 0.92f };
	FVec3 GroundColor{ 0.16f, 0.14f, 0.12f };
	FVec3 SunDirection{ 0.6f, 0.35f, 0.72f };
	FVec3 SunDiskColor{ 1.0f, 0.94f, 0.82f };
	float SunDiskIntensity = 6.0f;
	float SunDiskSharpness = 64.0f;
};

/// @brief The smooth dome WITHOUT the sun (`1`, `y`, `y^2` only: exactly the L2 band).
[[nodiscard]] inline FVec3 SkyDomeGradient(const FSkyDomeParams& Params, const FVec3& Direction) noexcept
{
	const FVec3 Unit = Direction.Normalized();
	const float Y    = (std::max)(-1.0f, (std::min)(Unit.Y, 1.0f));
	const float Y2   = Y * Y;

	FVec3 Color;
	const float Horizon[3] = { Params.HorizonColor.X, Params.HorizonColor.Y, Params.HorizonColor.Z };
	const float Zenith[3]  = { Params.ZenithColor.X, Params.ZenithColor.Y, Params.ZenithColor.Z };
	const float Ground[3]  = { Params.GroundColor.X, Params.GroundColor.Y, Params.GroundColor.Z };
	float       Out[3]     = { 0.0f, 0.0f, 0.0f };
	for (int Channel = 0; Channel < 3; ++Channel)
	{
		const float B = (Zenith[Channel] - Ground[Channel]) * 0.5f;
		const float C = (Zenith[Channel] + Ground[Channel]) * 0.5f - Horizon[Channel];
		Out[Channel]  = (std::max)(0.0f, Horizon[Channel] + B * Y + C * Y2);
	}
	Color.X = Out[0];
	Color.Y = Out[1];
	Color.Z = Out[2];
	return Color;
}

/// @brief The FULL sky radiance the `TextureCube` is baked with: the dome plus the soft sun disk.
[[nodiscard]] inline FVec3 SkyDomeRadiance(const FSkyDomeParams& Params, const FVec3& Direction) noexcept
{
	const FVec3 Unit   = Direction.Normalized();
	const FVec3 Base   = SkyDomeGradient(Params, Unit);
	const FVec3 SunDir = Params.SunDirection.Normalized();
	if (!(SunDir.LengthSq() > 0.0f) || !(Params.SunDiskIntensity > 0.0f))
	{
		return Base;
	}
	const float CosAngle = (std::max)(0.0f, Unit.Dot(SunDir));
	const float Lobe     = std::pow(CosAngle, (std::max)(1.0f, Params.SunDiskSharpness));
	const float Scale    = Lobe * Params.SunDiskIntensity;
	return FVec3{ Base.X + Params.SunDiskColor.X * Scale, Base.Y + Params.SunDiskColor.Y * Scale,
		Base.Z + Params.SunDiskColor.Z * Scale };
}

/// @brief Nine L2 spherical-harmonic coefficients, RGB (the standard Ramamoorthi ordering).
///
/// `[0] = Y(0,0)`, `[1] = Y(1,-1) ~ y`, `[2] = Y(1,0) ~ z`, `[3] = Y(1,1) ~ x`,
/// `[4] = Y(2,-2) ~ xy`, `[5] = Y(2,-1) ~ yz`, `[6] = Y(2,0) ~ 3z^2-1`, `[7] = Y(2,1) ~ xz`,
/// `[8] = Y(2,2) ~ x^2-y^2`.
struct FSkySh9
{
	float Coefficient[9][3] = {};

	/// @brief `true` when every coefficient is finite and the DC term is positive (a real ambient term).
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
		return bFinite && Coefficient[0][0] > 0.0f && Coefficient[0][1] > 0.0f
			&& Coefficient[0][2] > 0.0f;
	}
};

/// @brief The nine real L2 basis values at a unit direction (the ordering `FSkySh9` documents).
inline void Sh9EvaluateBasis(const FVec3& Direction, float (&OutBasis)[9]) noexcept
{
	const FVec3 Unit = Direction.Normalized();
	const float X = Unit.X;
	const float Y = Unit.Y;
	const float Z = Unit.Z;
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

/// @brief Reconstructs the SH RADIANCE in a direction (`sum(C_lm * Y_lm)`).
[[nodiscard]] inline FVec3 EvaluateSkyShRadiance(const FSkySh9& Sh, const FVec3& Direction) noexcept
{
	float Basis[9];
	Sh9EvaluateBasis(Direction, Basis);
	FVec3 Result{};
	for (int Index = 0; Index < 9; ++Index)
	{
		Result.X += Sh.Coefficient[Index][0] * Basis[Index];
		Result.Y += Sh.Coefficient[Index][1] * Basis[Index];
		Result.Z += Sh.Coefficient[Index][2] * Basis[Index];
	}
	return Result;
}

/// @brief The diffuse sky IRRADIANCE divided by pi for a surface normal (`A_l / pi` convolution).
///
/// `A_0 = pi`, `A_1 = 2pi/3`, `A_2 = pi/4`: this is the Lambertian convolution of the SH radiance, i.e.
/// the exact quantity a lambertian BRDF multiplies by its albedo. It is what a shader uses as the
/// ambient term, and it is what makes the SH coefficients directly usable as whole-scene lighting.
[[nodiscard]] inline FVec3 EvaluateSkyShIrradiance(const FSkySh9& Sh, const FVec3& Normal) noexcept
{
	static constexpr float KBandScale[9] = { 1.0f, 2.0f / 3.0f, 2.0f / 3.0f, 2.0f / 3.0f, 0.25f, 0.25f,
		0.25f, 0.25f, 0.25f };
	float Basis[9];
	Sh9EvaluateBasis(Normal, Basis);
	FVec3 Result{};
	for (int Index = 0; Index < 9; ++Index)
	{
		const float Scale = KBandScale[Index] * Basis[Index];
		Result.X += Sh.Coefficient[Index][0] * Scale;
		Result.Y += Sh.Coefficient[Index][1] * Scale;
		Result.Z += Sh.Coefficient[Index][2] * Scale;
	}
	return Result;
}

/// @brief W3-2 / SC-10: the cone-clipped sky irradiance (`EvaluateSHIrradiance`, UE 5.6 `SHCommon.ush`).
///
/// Ported from UE 5.6 `Engine/Shaders/Private/SHCommon.ush:291-336` (`EvaluateSHIrradiance(Direction,
/// CosThetaAO, SH)`, "From Horizon-Based Indirect Lighting"), expressed on THIS header's L2 coefficient
/// convention so the baked `FSkySh9` can be fed in directly.
///
/// The two conventions differ only by a SIGN on the four odd-m terms, and the substitution is exact:
///
///   `UE.V0.y = -C[1]`, `UE.V0.w = -C[3]`, `UE.V1.y = -C[5]`, `UE.V1.w = -C[7]`
///
/// Substituting those into UE's three-line expression removes every negation, which is why the body below
/// has no `-` in front of the y / x / yz / xz terms: the sign is already carried by the BASIS FUNCTION.
/// (A mixed-convention consumer would flip the directional lobe, which is exactly the defect the gap
/// report records for the pre-W3-2 `Sh9EvaluateBasis`.)
///
/// The cone weights are UE's `c0` / `c1` / `c2` normalized by their value at `CosThetaAO == 0`, which makes
/// the identity **`CosThetaAO == 0` reproduces `EvaluateSkyShIrradiance` BIT FOR BIT** — the assertion a
/// regression can make, and the reason the ambient term does not change when the cone is fully open:
///
///   `k0 = 1 - t^2`
///   `k1 = 1 - t^3`
///   `k2 = 3(1 - t^4) - 2(1 - t^2)`      with `t = CosThetaAO`
///
/// The per-band `A_l / pi` factors (`1`, `2/3`, `2/3`, `2/3`, `1/4`, ...) are `EvaluateSkyShIrradiance`'s
/// and are applied here too, so the two functions differ ONLY by the cone.
///
/// @param CosThetaAO `cos` of the cone's half angle: `0` = a full hemisphere around the normal (no
///                   clipping), `1` = a completely occluded normal (the result is `0`).
[[nodiscard]] inline FVec3 EvaluateSkyShIrradianceAoCone(const FSkySh9& Sh, const FVec3& Normal,
	float CosThetaAO) noexcept
{
	static constexpr float KBandScale[9] = { 1.0f, 2.0f / 3.0f, 2.0f / 3.0f, 2.0f / 3.0f, 0.25f, 0.25f,
		0.25f, 0.25f, 0.25f };
	// Band 2 covers the five l == 2 coefficients (4, 5, 6, 7, 8).
	static constexpr std::uint32_t KBandIndex[9] = { 0u, 1u, 1u, 1u, 2u, 2u, 2u, 2u, 2u };

	const float T      = (std::isfinite(CosThetaAO) ? (std::max)(-1.0f, (std::min)(CosThetaAO, 1.0f)) : 0.0f);
	const float T2     = T * T;
	const float T3     = T2 * T;
	const float T4     = T2 * T2;
	const float KCone[3] = { (std::max)(0.0f, 1.0f - T2), (std::max)(0.0f, 1.0f - T3),
		(std::max)(0.0f, 3.0f * (1.0f - T4) - 2.0f * (1.0f - T2)) };

	float Basis[9];
	Sh9EvaluateBasis(Normal, Basis);
	FVec3 Result{};
	for (int Index = 0; Index < 9; ++Index)
	{
		const float Scale = KBandScale[Index] * KCone[KBandIndex[Index]] * Basis[Index];
		Result.X += Sh.Coefficient[Index][0] * Scale;
		Result.Y += Sh.Coefficient[Index][1] * Scale;
		Result.Z += Sh.Coefficient[Index][2] * Scale;
	}
	return Result;
}

/// @brief W3-2 / SC-10: the direction the SH's first band points at (`GetMaximumDirection`, UE 5.6).
///
/// Ported from UE 5.6 `Engine/Shaders/Private/SHCommon.ush:203-210` (`GetMaximumDirection`):
/// `normalize(float3(-V.w, -V.y, V.z))` on UE's basis. With the sign mapping documented on
/// `EvaluateSkyShIrradianceAoCone` (`UE.V0.y = -C[1]`, `UE.V0.w = -C[3]`, `UE.V0.z = C[2]`) the two
/// negations cancel, so on THIS header's convention the answer is simply `normalize(C[3], C[1], C[2])`:
/// the three `l == 1` coefficients ARE the direction of maximum radiance.
///
/// A degenerate (near-zero) first band returns `{0, 1, 0}` (straight up), which is the safe "the sky is
/// uniform" answer rather than a NaN.
[[nodiscard]] inline FVec3 EvaluateSkyShMaximumDirection(const FSkySh9& Sh) noexcept
{
	// Per-channel coefficients are collapsed onto the Rec.709 luminance FIRST: mixing the three colour
	// channels into one vector would produce a direction that depends on the colour's own spread.
	const auto Luma = [](const float (&Coefficient)[3]) noexcept
	{
		return 0.2126f * Coefficient[0] + 0.7152f * Coefficient[1] + 0.0722f * Coefficient[2];
	};
	const FVec3 Direction{ Luma(Sh.Coefficient[3]), Luma(Sh.Coefficient[1]), Luma(Sh.Coefficient[2]) };
	const float LengthSq = Direction.LengthSq();
	if (!(LengthSq > 1.0e-8f) || !std::isfinite(LengthSq))
	{
		return FVec3{ 0.0f, 1.0f, 0.0f };
	}
	return Direction / std::sqrt(LengthSq);
}

/// @brief The direction a `TextureCube` face texel looks at (Vulkan's face / uv convention).
///
/// Face order is `+X, -X, +Y, -Y, +Z, -Z` (the `VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT` order) and `U/V`
/// are the NORMALIZED texel centres (`U` right, `V` DOWN, i.e. row 0 is the top of the face). This is
/// deliberately the same table the hardware `samplerCube` uses, so a GPU sample of a baked cube at a
/// known texel is a real test of the upload + face mapping, not a tautology.
[[nodiscard]] inline FVec3 SkyCubeFaceDirection(std::uint32_t Face, float U, float V) noexcept
{
	const float S = U * 2.0f - 1.0f;
	const float T = V * 2.0f - 1.0f;
	switch (Face % 6u)
	{
	case 0u: return FVec3{ 1.0f, -T, -S }.Normalized(); // +X
	case 1u: return FVec3{ -1.0f, -T, S }.Normalized(); // -X
	case 2u: return FVec3{ S, 1.0f, T }.Normalized();  // +Y
	case 3u: return FVec3{ S, -1.0f, -T }.Normalized(); // -Y
	case 4u: return FVec3{ S, -T, 1.0f }.Normalized(); // +Z
	default: return FVec3{ -S, -T, -1.0f }.Normalized(); // -Z
	}
}

/// @brief A rectangular sub-rectangle of the physical atlas, in TEXELS (SC-09: cards are not square).
///
/// `FAtlasRect` is a SQUARE buddy block and stays exactly as it was (its `Overlaps` / `Contains` /
/// `Size` semantics are asserted by the W0 regressions). A non-square card -- what the aspect-biased
/// resolution produces -- needs a second edge, and inventing a new type is cheaper than changing the
/// meaning of a type every existing caller already compares.
struct FSurfaceCacheTexelRect
{
	std::uint32_t X      = 0;
	std::uint32_t Y      = 0;
	std::uint32_t Width  = 0;
	std::uint32_t Height = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return Width != 0u && Height != 0u;
	}

	[[nodiscard]] constexpr std::uint32_t MaxX() const noexcept { return X + Width; }
	[[nodiscard]] constexpr std::uint32_t MaxY() const noexcept { return Y + Height; }

	/// @brief `true` when the two rects share at least one texel (edge contact is NOT an overlap).
	[[nodiscard]] constexpr bool Overlaps(const FSurfaceCacheTexelRect& Rhs) const noexcept
	{
		if (!IsValid() || !Rhs.IsValid())
		{
			return false;
		}
		return X < Rhs.MaxX() && Rhs.X < MaxX() && Y < Rhs.MaxY() && Rhs.Y < MaxY();
	}

	/// @brief The legacy square view of this rect (`Size` = the LONGER edge).
	///
	/// Every consumer that predates SC-09 keeps working: a square card converts to a byte-identical
	/// `FAtlasRect`, and a non-square one still reports a usable origin/size for anything that only
	/// needs a conservative bound.
	[[nodiscard]] constexpr FAtlasRect ToAtlasRect() const noexcept
	{
		FAtlasRect Rect;
		Rect.X    = X;
		Rect.Y    = Y;
		Rect.Size = (Width > Height) ? Width : Height;
		return Rect;
	}

	[[nodiscard]] constexpr bool operator==(const FSurfaceCacheTexelRect&) const noexcept = default;
};

static_assert(std::is_trivially_copyable_v<FSurfaceCacheTexelRect>,
	"a texel rect is a plain value: it is copied into every object's residency bookkeeping");

/// @brief SC-09: the atlas UV of a card's tile sampled as a CONTINUOUS (bilinear) coordinate.
///
/// This is the CPU mirror of the GLSL `SurfaceCacheCardAtlasUvBilinear`, and it is the piece that makes
/// `LinearClamp` legal: the `[0, 1]` card coordinate is mapped onto the tile's VIRTUAL square, i.e. the
/// texel CENTRES `[0.5, VirtualEdge - 0.5]`. A full-page card therefore uses `VirtualEdge = 127`
/// (`KSurfaceCacheVirtualPageSize`), so the outermost bilinear tap's half-texel footprint still lands
/// inside the 128-texel page and can never read a neighbouring card. A SUB-ALLOCATED tile is surrounded
/// by real neighbours' texels in the same page, so it keeps its own edge (`VirtualEdge = tile edge`).
///
/// @param Tile      The card's tile (atlas texels).
/// @param U,V       The card-local `[-1, 1]` coordinates (clamped here, exactly like the GLSL).
/// @param AtlasSize The atlas edge in texels.
[[nodiscard]] inline FVec2 ComputeCardVirtualPageUv(const FSurfaceCacheTexelRect& Tile, float U, float V,
	float AtlasSize) noexcept
{
	const float EdgeX = static_cast<float>((Tile.Width == 0u) ? 1u : Tile.Width);
	const float EdgeY = static_cast<float>((Tile.Height == 0u) ? 1u : Tile.Height);
	const float Page  = static_cast<float>(KSurfaceCachePhysicalPageSize);
	const float VirtualX = (EdgeX >= Page - 0.5f) ? static_cast<float>(KSurfaceCacheVirtualPageSize) : EdgeX;
	const float VirtualY = (EdgeY >= Page - 0.5f) ? static_cast<float>(KSurfaceCacheVirtualPageSize) : EdgeY;

	const float LocalU = (std::max)(0.0f, (std::min)((std::isfinite(U) ? U * 0.5f + 0.5f : 0.0f), 1.0f));
	const float LocalV = (std::max)(0.0f, (std::min)((std::isfinite(V) ? V * 0.5f + 0.5f : 0.0f), 1.0f));
	const float TexelX = static_cast<float>(Tile.X) + KSurfaceCachePageBorderTexels
		+ LocalU * (VirtualX - 1.0f);
	const float TexelY = static_cast<float>(Tile.Y) + KSurfaceCachePageBorderTexels
		+ LocalV * (VirtualY - 1.0f);
	const float Size = (AtlasSize > 0.0f) ? AtlasSize : 1.0f;
	return FVec2{ TexelX / Size, TexelY / Size };
}

/// @brief How the static G-Buffer of one card is ENCODED (SC-08).
///
/// `Legacy` is the W0 contract and the default, byte for byte: linear `R8G8B8A8_UNorm` albedo, a
/// 3-channel `0.5 * n + 0.5` normal whose `w` is the coverage byte, and one `R8_UNorm` byte of
/// card-local depth where `0` means "no surface". Every existing capture path, atlas format, upload
/// byte count and regression stays exactly as it was.
///
/// `SqrtAlbedo` is the UE 5.6 `LumenCardBasePass.ush:148-152` encoding, and it changes FOUR things at
/// once because they only make sense together:
///   - albedo is stored as `sqrt(colour)` (decoded by squaring), which spends the 8 bits where the eye
///     is (the dark end); `Albedo.a` becomes `Opacity` instead of a constant 255;
///   - the normal is TWO channels (`xy`, `n.z` reconstructed as `sqrt(1 - x^2 - y^2)`) and `w` is the
///     `bValid` coverage bit -- an empty texel therefore contributes a weight of exactly 0;
///   - depth is a 16-bit half (`R16_SFloat`) whose `1.0` sentinel means "no surface" (the far end),
///     which is the direction UE's `ClearValue = 1.0` uses;
///   - a mirror `R8` depth byte is still produced, so an atlas that is still `R8_UNorm` keeps working.
enum class ESurfaceCacheCaptureEncodingType : std::uint32_t
{
	Legacy     = 0, ///< linear albedo / 3-channel normal / R8 depth (W0-compatible, the default)
	SqrtAlbedo = 1, ///< `LumenCardBasePass.ush` encoding: sqrt albedo + Opacity + 2-channel normal + R16
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The GPU ABI (one 112-byte record per card; the GLSL struct below matches it byte for byte)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Flag bits of `FSurfaceCacheCardGpu::Meta[3]`.
enum class ESurfaceCacheCardFlags : std::uint32_t
{
	None     = 0,
	Valid    = 1u << 0, ///< the record addresses a live card (a removed card simply clears the bit)
	Uploaded = 1u << 1, ///< the static G-Buffer of this card has been captured
	/// @brief The card's WORLD +u axis is MIRRORED relative to the object's scaled local +u axis.
	///
	/// This is the `bAxisXFlipped` that `TLumenCardOBB::Transform` reports for an object transform with a
	/// negative determinant (`(-1, 1, 1)`). The shader compensates by negating the card-space X component
	/// of every vector it maps, which is what keeps a mirrored instance's lighting identical to the
	/// unmirrored one instead of flipping its whole normal field.
	AxisXFlipped = 1u << 2,
};

/// @brief `UE_DELTA` from `UnrealMathUtility.h`: the epsilon `TLumenCardOBB::Transform` divides by.
inline constexpr float KCardObbEpsilon = 1.0e-4f;

/// @brief One card's OBB expressed in WORLD space (the value `TransformCardObb` produces).
///
/// `AxisX/Y/Z` are an ORTHONORMAL right-handed basis (`AxisX x AxisY == AxisZ`), `Extent` is the local
/// half extent SCALED by the transform's axis lengths, and `bAxisXFlipped` records that the world X axis
/// had to be re-derived from Y and Z because the transform mirrored the card.
struct FCardWorldObb
{
	FVec3 Origin{ 0.0f, 0.0f, 0.0f }; ///< the card centre, transformed to world space
	FVec3 AxisX{ 1.0f, 0.0f, 0.0f };  ///< world +u axis (unit)
	FVec3 AxisY{ 0.0f, 1.0f, 0.0f };  ///< world +v axis (unit)
	FVec3 AxisZ{ 0.0f, 0.0f, 1.0f };  ///< world outward normal (unit)
	FVec3 Extent{ 1.0f, 1.0f, 1.0f }; ///< half extents in world units (`LocalExtent * axis lengths`)
	bool  bAxisXFlipped = false;      ///< `dot(ScaledXAxis, WorldAxisX) < 0` (a mirrored instance)
};

static_assert(std::is_trivially_copyable_v<FCardWorldObb>,
	"a world OBB is a plain value: it is returned by value and stored in per-object bookkeeping");

/// @brief `LocalToWorld` applied to a POSITION (column-major `FMat4`, translation in column 3).
[[nodiscard]] inline FVec3 TransformCardPosition(const FMat4& Matrix, const FVec3& Position) noexcept
{
	return FVec3{
		Matrix.At(0, 0) * Position.X + Matrix.At(1, 0) * Position.Y + Matrix.At(2, 0) * Position.Z
			+ Matrix.At(3, 0),
		Matrix.At(0, 1) * Position.X + Matrix.At(1, 1) * Position.Y + Matrix.At(2, 1) * Position.Z
			+ Matrix.At(3, 1),
		Matrix.At(0, 2) * Position.X + Matrix.At(1, 2) * Position.Y + Matrix.At(2, 2) * Position.Z
			+ Matrix.At(3, 2) };
}

/// @brief `LocalToWorld` applied to a DIRECTION (no translation, scale preserved on purpose).
[[nodiscard]] inline FVec3 TransformCardDirection(const FMat4& Matrix, const FVec3& Direction) noexcept
{
	return FVec3{
		Matrix.At(0, 0) * Direction.X + Matrix.At(1, 0) * Direction.Y + Matrix.At(2, 0) * Direction.Z,
		Matrix.At(0, 1) * Direction.X + Matrix.At(1, 1) * Direction.Y + Matrix.At(2, 1) * Direction.Z,
		Matrix.At(0, 2) * Direction.X + Matrix.At(1, 2) * Direction.Y + Matrix.At(2, 2) * Direction.Z };
}

/// @brief Gram-Schmidt + degenerate fallback, ported 1:1 from UE 5.6.
///
/// Ported from UE 5.6: `Engine/Source/Runtime/Core/Public/Math/Vector.h:2247-2270`
/// (`TVector<T>::CreateOrthonormalBasis`), which `TLumenCardOBB::Transform` calls after re-deriving the
/// X axis. The `UE_DELTA` thresholds and the `Y x Z` / `X x Z` fallbacks are kept verbatim: a card whose
/// axis is (nearly) parallel to Z would otherwise normalize a zero vector and poison the whole record
/// with NaN.
inline void CreateCardOrthonormalBasis(FVec3& XAxis, FVec3& YAxis, FVec3& ZAxis) noexcept
{
	const float ZDotZ = ZAxis.Dot(ZAxis);
	const float SafeZ = (ZDotZ > 1.0e-12f) ? ZDotZ : 1.0f;

	XAxis = XAxis - ZAxis * (XAxis.Dot(ZAxis) / SafeZ);
	YAxis = YAxis - ZAxis * (YAxis.Dot(ZAxis) / SafeZ);

	if (XAxis.LengthSq() < KCardObbEpsilon * KCardObbEpsilon)
	{
		XAxis = YAxis.Cross(ZAxis);
	}
	if (YAxis.LengthSq() < KCardObbEpsilon * KCardObbEpsilon)
	{
		YAxis = XAxis.Cross(ZAxis);
	}

	XAxis = XAxis.Normalized();
	YAxis = YAxis.Normalized();
	ZAxis = ZAxis.Normalized();
}

/// @brief Pushes one card's object-local OBB through `LocalToWorld` (non-uniform scale included).
///
/// Ported from UE 5.6: `Engine/Source/Runtime/Engine/Public/MeshCardRepresentation.h:114-141`
/// (`TLumenCardOBB::Transform`), the routine Lumen uses to move a mesh card into world space. Every step
/// is kept in the same order, because the order is what makes the result well defined:
///
///   1. the origin is transformed as a POSITION;
///   2. the three local axes are transformed as VECTORS (so a `(1, 4, 1)` scale stretches them);
///   3. `AxisY` / `AxisZ` are re-normalized (that is the "non-uniform scale keeps the basis orthonormal"
///      guarantee), X is re-derived from them and the basis is Gram-Schmidt'd;
///   4. `bAxisXFlipped` is `dot(ScaledXAxis, AxisX) < 0` -- a negative determinant (a mirror) shows up
///      here and NOWHERE else, because a re-derived X always forms a right-handed basis;
///   5. the extent is scaled by the three axis lengths and the Z extent is floored at `1.0` (UE does the
///      same, which keeps a flat card's depth slab non-degenerate).
///
/// @note Handedness adaptation (deliberate, and the ONE place this port is not literally UE's line):
///       UE writes `AxisX = CrossProduct(AxisZ, AxisY)` because a UE mesh card is built with
///       `AxisX = AxisZ x AxisY` (see `MeshCardRepresentation.cpp:117-121`, `SetCardsFromBounds`), i.e.
///       UE's card basis is LEFT-handed (`AxisX x AxisY == -AxisZ`). Maho's six canonical faces are
///       RIGHT-handed (`AxisX x AxisY == AxisZ`, see `GetCardDirectionBasis`), so the same re-derivation
///       is `AxisX = AxisY x AxisZ`. Copying UE's sign verbatim would report `bAxisXFlipped == true` for
///       an IDENTITY transform of every Maho card, which is exactly the flag's opposite meaning.
///
/// @note Precondition (checked by `RegisterObject`): the card's local axes are the canonical
///       `GetCardDirectionBasis(Card.Direction)` ones, because the GPU record stores the WORLD basis and
///       the shader rebuilds the LOCAL basis from the direction nibble.
[[nodiscard]] inline FCardWorldObb TransformCardObb(const FMeshCardDesc& Card,
	const FMat4& LocalToWorld) noexcept
{
	const FVec3 LocalAxisX = Card.AxisX.Normalized();
	const FVec3 LocalAxisY = Card.AxisY.Normalized();
	const FVec3 LocalAxisZ = Card.GetNormal();

	FCardWorldObb World;
	World.Origin = TransformCardPosition(LocalToWorld, Card.LocalCenter);

	const FVec3 ScaledXAxis = TransformCardDirection(LocalToWorld, LocalAxisX);
	const FVec3 ScaledYAxis = TransformCardDirection(LocalToWorld, LocalAxisY);
	const FVec3 ScaledZAxis = TransformCardDirection(LocalToWorld, LocalAxisZ);
	const float XAxisLength = ScaledXAxis.Length();
	const float YAxisLength = ScaledYAxis.Length();
	const float ZAxisLength = ScaledZAxis.Length();

	World.AxisY = ScaledYAxis / (std::max)(YAxisLength, KCardObbEpsilon);
	World.AxisZ = ScaledZAxis / (std::max)(ZAxisLength, KCardObbEpsilon);
	World.AxisX = World.AxisY.Cross(World.AxisZ);
	CreateCardOrthonormalBasis(World.AxisX, World.AxisY, World.AxisZ);

	World.bAxisXFlipped = ScaledXAxis.Dot(World.AxisX) < 0.0f;

	World.Extent = FVec3{ Card.LocalExtent.X * XAxisLength, Card.LocalExtent.Y * YAxisLength,
		Card.LocalExtent.Z * ZAxisLength };
	World.Extent.Z = (std::max)(World.Extent.Z, 1.0f);
	return World;
}

/// @brief One card as the GPU sees it: a 112-byte, 16-byte-aligned record (std430-compatible).
///
/// Every row is a `vec4`/`uvec4` on purpose: a `vec3` in std430 would be padded to 16 anyway, and
/// spelling the padding explicitly is what keeps `offsetof` assertions possible on the CPU side.
///
/// **Space contract (SC-01).** The record mixes TWO spaces on purpose, and which is which is what makes
/// a rotated / mirrored / non-uniformly scaled object light correctly:
///   - `CenterExtentZ` and the `w` extents are OBJECT-LOCAL: they are what the card projection (depth and
///     atlas UV) divides by, and the consumer already holds an object-local position;
///   - the three `WorldAxis*` rows and `WorldOrigin` are WORLD space: direct light and the sky dome are
///     world-space quantities, so the atlas normal has to be mapped out of object space FIRST;
///   - the object-local basis is NOT stored: it is `GetCardDirectionBasis(Meta.y)`, exactly, for all six
///     faces, so the shader can rebuild it with a six-way switch instead of paying nine floats of ABI
///     for information the direction nibble already carries.
struct alignas(16) FSurfaceCacheCardGpu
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

static_assert(sizeof(FSurfaceCacheCardGpu) == 112,
	"a card record is seven 16-byte rows: the std430 layout the GLSL struct declares");
static_assert(offsetof(FSurfaceCacheCardGpu, WorldOrigin) == 64,
	"the WorldOrigin row must sit at byte 64 or the shader reads the wrong field");
static_assert(offsetof(FSurfaceCacheCardGpu, AtlasRect) == 80,
	"the AtlasRect row must sit at byte 80 or the shader reads the wrong field");
static_assert(offsetof(FSurfaceCacheCardGpu, Meta) == 96,
	"the Meta row must sit at byte 96 or the shader reads the wrong field");
static_assert(std::is_trivially_copyable_v<FSurfaceCacheCardGpu>,
	"a card record crosses the DLL boundary and the SSBO upload as plain bytes");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5b) SC-06: the PER-OBJECT mesh-cards record (`CardLookup[6]`): 80 bytes, 16-byte aligned
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Flag bits of `FSurfaceCacheMeshCardsGpu::Meta`.
enum class ESurfaceCacheMeshCardsFlags : std::uint32_t
{
	None           = 0,
	Valid          = 1u << 0, ///< the record addresses a live object
	MostlyTwoSided = 1u << 1, ///< UE's `bMostlyTwoSided`: foliage / cloth, both facings get a card
	/// @brief A bit per direction (`DirectionMaskShift + Direction`): the direction has at least one card.
	DirectionMaskShift = 8u,
};

/// @brief How many directions one object's `CardLookup` table covers (`6`, one per axis-aligned face).
inline constexpr std::uint32_t KSurfaceCacheCardLookupCount = KSurfaceCardDirectionCount;

/// @brief Packs a `CardLookup` entry: bits `0..15` = first card slot inside the object's range,
///        bits `16..23` = card count for that direction, bits `24..31` reserved (`0`).
///
/// This is the Maho equivalent of UE 5.6 `LumenCardCommon.ush:199-248` `FLumenMeshCardsData.CardLookup[6]`
/// (`Engine/ShaderParameterStruct` side: `FLumenMeshCards::CardLookup[NumAxisAlignedDirections]`). UE
/// packs a per-direction card BITMASK; Maho packs `(first, count)` instead because its cards are stored
/// contiguously per object, which turns "which cards do I sample for this surface" into ONE range read
/// instead of a bit scan -- still O(6), and one indirection cheaper.
[[nodiscard]] constexpr std::uint32_t MakeSurfaceCacheCardLookup(std::uint32_t FirstCardIndex,
	std::uint32_t CardCount) noexcept
{
	const std::uint32_t First = FirstCardIndex & 0xFFFFu;
	const std::uint32_t Count = CardCount & 0xFFu;
	return First | (Count << 16u);
}

/// @brief The first card slot of a `CardLookup` entry (relative to the object's `CardOffset`).
[[nodiscard]] constexpr std::uint32_t GetSurfaceCacheCardLookupFirst(std::uint32_t Lookup) noexcept
{
	return Lookup & 0xFFFFu;
}

/// @brief How many cards the `CardLookup` entry covers (`0` = this direction has no card).
[[nodiscard]] constexpr std::uint32_t GetSurfaceCacheCardLookupCount(std::uint32_t Lookup) noexcept
{
	return (Lookup >> 16u) & 0xFFu;
}

/// @brief One object's mesh-cards record: the GPU's `FLumenMeshCardsData` equivalent (SC-06).
///
/// Layout (five 16-byte rows, 80 bytes, std430-compatible -- every row is a `vec4`/`uvec4`):
///
///   row 0 `WorldBoundsCenter` : xyz = object world AABB centre, w = the AABB sphere radius
///   row 1 `WorldBoundsExtent` : xyz = object world AABB half extent, w = unused (`0`)
///   row 2 `Meta`              : x = object id, y = card count, z = card offset, w = flags
///   row 3 `CardLookup0`       : directions `0..3`, each `MakeSurfaceCacheCardLookup(First, Count)`
///   row 4 `CardLookup1`       : directions `4..5` packed the same way, `z/w` reserved (`0`)
///
/// Why it exists: the pre-SC-03 sampler walked the WHOLE card table (`for (i < CardCount)`) and filtered
/// by `ObjectId`, i.e. 64 x 112-byte record reads (~7 KB) per shaded point. With this record a shading
/// point reads ONE 80-byte record and then at most one 112-byte record per direction: 6 reads, a 10x
/// reduction, and the `ObjectId` compare disappears entirely.
///
/// The AABB rows are what UE calls `MeshCardsInstance.Bounds`; they let a consumer reject an object with
/// one box test before touching a single card.
struct alignas(16) FSurfaceCacheMeshCardsGpu
{
	/// xyz = object world AABB centre, w = the AABB's bounding-sphere radius
	float         WorldBoundsCenter[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	/// xyz = object world AABB half extent, w unused (`0`)
	float         WorldBoundsExtent[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	/// x = object id, y = card count, z = first card slot in the card SSBO, w = flags
	std::uint32_t Meta[4] = { 0u, 0u, 0u, 0u };
	/// directions `0..3` (+X, -X, +Y, -Y), each `(first | count << 16)`
	std::uint32_t CardLookup0[4] = { 0u, 0u, 0u, 0u };
	/// directions `4..5` (+Z, -Z) in `x/y`; `z/w` reserved (`0`)
	std::uint32_t CardLookup1[4] = { 0u, 0u, 0u, 0u };

	/// @brief The packed `CardLookup` entry of one direction (`0` outside `0..5`).
	[[nodiscard]] constexpr std::uint32_t GetCardLookup(std::uint32_t Direction) const noexcept
	{
		switch (Direction)
		{
		case 0u: return CardLookup0[0];
		case 1u: return CardLookup0[1];
		case 2u: return CardLookup0[2];
		case 3u: return CardLookup0[3];
		case 4u: return CardLookup1[0];
		case 5u: return CardLookup1[1];
		default: return 0u;
		}
	}

	/// @brief Writes one direction's packed `CardLookup` entry (`false` outside `0..5`).
	constexpr bool SetCardLookup(std::uint32_t Direction, std::uint32_t Lookup) noexcept
	{
		switch (Direction)
		{
		case 0u: CardLookup0[0] = Lookup; return true;
		case 1u: CardLookup0[1] = Lookup; return true;
		case 2u: CardLookup0[2] = Lookup; return true;
		case 3u: CardLookup0[3] = Lookup; return true;
		case 4u: CardLookup1[0] = Lookup; return true;
		case 5u: CardLookup1[1] = Lookup; return true;
		default: return false;
		}
	}

	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return (Meta[3] & static_cast<std::uint32_t>(ESurfaceCacheMeshCardsFlags::Valid)) != 0u;
	}
};

static_assert(sizeof(FSurfaceCacheMeshCardsGpu) == 80,
	"a mesh-cards record is FIVE 16-byte rows: the std430 layout the GLSL struct declares");
static_assert(alignof(FSurfaceCacheMeshCardsGpu) == 16,
	"the record must be 16-byte aligned or a std430 array stride would disagree with sizeof");
static_assert(offsetof(FSurfaceCacheMeshCardsGpu, Meta) == 32,
	"the Meta row must sit at byte 32 or the shader reads the wrong field");
static_assert(offsetof(FSurfaceCacheMeshCardsGpu, CardLookup0) == 48,
	"the first CardLookup row must sit at byte 48");
static_assert(offsetof(FSurfaceCacheMeshCardsGpu, CardLookup1) == 64,
	"the second CardLookup row must sit at byte 64");
static_assert(std::is_trivially_copyable_v<FSurfaceCacheMeshCardsGpu>,
	"a mesh-cards record crosses the DLL boundary and the SSBO upload as plain bytes");

/// @brief Builds one object's mesh-cards record from its cards + their card-slot range (SC-06).
///
/// @param Cards        The object's cards, in slot order (`CardIndex == Cards[i]`'s slot).
/// @param FirstSlot    The card-table slot of `Cards[0]` (the object's `CardOffset`).
/// @param ObjectId     The object id (kept as the second line of defence against a stale record).
/// @param WorldCenter  Object world AABB centre.
/// @param WorldExtent  Object world AABB half extent.
/// @param Flags        `ESurfaceCacheMeshCardsFlags` bits (`Valid` is set by the caller).
[[nodiscard]] inline FSurfaceCacheMeshCardsGpu MakeSurfaceCacheMeshCardsGpu(std::span<const FMeshCardDesc> Cards,
	std::uint32_t FirstSlot, std::uint32_t ObjectId, const FVec3& WorldCenter, const FVec3& WorldExtent,
	std::uint32_t Flags) noexcept
{
	FSurfaceCacheMeshCardsGpu Record;
	Record.WorldBoundsCenter[0] = WorldCenter.X;
	Record.WorldBoundsCenter[1] = WorldCenter.Y;
	Record.WorldBoundsCenter[2] = WorldCenter.Z;
	Record.WorldBoundsCenter[3] = WorldExtent.Length();

	Record.WorldBoundsExtent[0] = WorldExtent.X;
	Record.WorldBoundsExtent[1] = WorldExtent.Y;
	Record.WorldBoundsExtent[2] = WorldExtent.Z;
	Record.WorldBoundsExtent[3] = 0.0f;

	Record.Meta[0] = ObjectId;
	Record.Meta[1] = static_cast<std::uint32_t>(Cards.size());
	Record.Meta[2] = FirstSlot;
	Record.Meta[3] = Flags;

	// ONE pass over the cards fills the per-direction (first, count) runs. A card set is emitted in
	// direction order by `BuildMeshCards`, but a hand-authored set need not be, so the run is rebuilt
	// from scratch: `Direction` is the sort key the shader indexes by, and a wrong run is a wrong picture.
	std::uint32_t DirectionFirst[KSurfaceCacheCardLookupCount] = { 0u, 0u, 0u, 0u, 0u, 0u };
	std::uint32_t DirectionCount[KSurfaceCacheCardLookupCount] = { 0u, 0u, 0u, 0u, 0u, 0u };
	for (std::uint32_t CardIndex = 0; CardIndex < static_cast<std::uint32_t>(Cards.size()); ++CardIndex)
	{
		const std::uint32_t Direction = static_cast<std::uint32_t>(Cards[CardIndex].Direction)
			% KSurfaceCacheCardLookupCount;
		if (DirectionCount[Direction] == 0u)
		{
			DirectionFirst[Direction] = CardIndex;
		}
		++DirectionCount[Direction];
	}
	std::uint32_t Mask = Flags;
	for (std::uint32_t Direction = 0; Direction < KSurfaceCacheCardLookupCount; ++Direction)
	{
		(void)Record.SetCardLookup(Direction,
			MakeSurfaceCacheCardLookup(DirectionFirst[Direction], DirectionCount[Direction]));
		if (DirectionCount[Direction] != 0u)
		{
			Mask |= 1u << (static_cast<std::uint32_t>(ESurfaceCacheMeshCardsFlags::DirectionMaskShift)
				+ Direction);
		}
	}
	Record.Meta[3] = Mask;
	return Record;
}

/// @brief `true` when the card's local axes really are the canonical basis of its direction.
///
/// The GPU record keeps only the WORLD basis (see the space contract above), so the shader rebuilds the
/// object-local basis from `Meta.y` with the six-way switch `SurfaceCacheCardLocalBasis`. A card built by
/// `BuildMeshCards` always satisfies this; a caller that hand-authored rotated `AxisX/Y/Z` for a fixed
/// `Direction` would be projected with the WRONG basis and render a silently wrong image, so
/// `RegisterObject` refuses it instead.
[[nodiscard]] inline bool IsCanonicalCardBasis(const FMeshCardDesc& Card) noexcept
{
	FVec3 AxisX{ 1.0f, 0.0f, 0.0f };
	FVec3 AxisY{ 0.0f, 1.0f, 0.0f };
	FVec3 AxisZ{ 0.0f, 0.0f, 1.0f };
	GetCardDirectionBasis(Card.Direction, AxisX, AxisY, AxisZ);
	constexpr float Tolerance = 1.0e-4f;
	const FVec3 Normal = Card.GetNormal();
	return std::fabs(Card.AxisX.Normalized().Dot(AxisX) - 1.0f) <= Tolerance
		&& std::fabs(Card.AxisY.Normalized().Dot(AxisY) - 1.0f) <= Tolerance
		&& std::fabs(Normal.Dot(AxisZ) - 1.0f) <= Tolerance;
}

/// @brief Builds the GPU record of one CPU card + its atlas rect under `LocalToWorld`.
///
/// `LocalToWorld` defaults to the identity matrix, which is what keeps every existing caller (which only
/// knew about object-local cards) byte-for-byte compatible: an identity transform yields world axes equal
/// to the local ones, `bAxisXFlipped == false`, and `WorldOrigin == LocalCenter`, so the shader's world
/// normal collapses back onto the object-local normal it used before SC-01.
[[nodiscard]] inline FSurfaceCacheCardGpu MakeSurfaceCacheCardGpu(const FMeshCardDesc& Card,
	const FAtlasRect& Rect, std::uint32_t ObjectId, std::uint32_t Flags,
	const FMat4& LocalToWorld = FMat4::Identity()) noexcept
{
	const FCardWorldObb World = TransformCardObb(Card, LocalToWorld);

	FSurfaceCacheCardGpu Record;
	Record.CenterExtentZ[0] = Card.LocalCenter.X;
	Record.CenterExtentZ[1] = Card.LocalCenter.Y;
	Record.CenterExtentZ[2] = Card.LocalCenter.Z;
	Record.CenterExtentZ[3] = (std::max)(Card.LocalExtent.Z, 1.0e-5f);
	Record.WorldAxisXExtentX[0] = World.AxisX.X;
	Record.WorldAxisXExtentX[1] = World.AxisX.Y;
	Record.WorldAxisXExtentX[2] = World.AxisX.Z;
	Record.WorldAxisXExtentX[3] = (std::max)(Card.LocalExtent.X, 1.0e-5f);
	Record.WorldAxisYExtentY[0] = World.AxisY.X;
	Record.WorldAxisYExtentY[1] = World.AxisY.Y;
	Record.WorldAxisYExtentY[2] = World.AxisY.Z;
	Record.WorldAxisYExtentY[3] = (std::max)(Card.LocalExtent.Y, 1.0e-5f);
	Record.WorldAxisZ[0] = World.AxisZ.X;
	Record.WorldAxisZ[1] = World.AxisZ.Y;
	Record.WorldAxisZ[2] = World.AxisZ.Z;
	Record.WorldAxisZ[3] = 0.0f;
	Record.WorldOrigin[0] = World.Origin.X;
	Record.WorldOrigin[1] = World.Origin.Y;
	Record.WorldOrigin[2] = World.Origin.Z;
	Record.WorldOrigin[3] = 0.0f;
	Record.AtlasRect[0] = static_cast<float>(Rect.X);
	Record.AtlasRect[1] = static_cast<float>(Rect.Y);
	Record.AtlasRect[2] = static_cast<float>(Rect.Size);
	Record.AtlasRect[3] = 0.0f;
	Record.Meta[0] = Card.ResolutionX;
	Record.Meta[1] = static_cast<std::uint32_t>(Card.Direction);
	Record.Meta[2] = ObjectId;
	Record.Meta[3] = Flags
		| (World.bAxisXFlipped ? static_cast<std::uint32_t>(ESurfaceCacheCardFlags::AxisXFlipped)
							   : 0u);
	return Record;
}

/// @brief SC-09: stamps a card record's TILE (both edges) into its `AtlasRect` row.
///
/// `MakeSurfaceCacheCardGpu` is fed an `FAtlasRect` (square) so every pre-SC-09 caller keeps working; a
/// NON-square card -- what the aspect-biased resolution produces -- carries its two edges here, in
/// `AtlasRect.z` (X) and `AtlasRect.w` (Y). The GLSL reads them through `SurfaceCacheCardEdgeX/Y`.
inline void SetSurfaceCacheCardGpuTile(FSurfaceCacheCardGpu& Record,
	const FSurfaceCacheTexelRect& Tile) noexcept
{
	if (!Tile.IsValid())
	{
		return;
	}
	Record.AtlasRect[0] = static_cast<float>(Tile.X);
	Record.AtlasRect[1] = static_cast<float>(Tile.Y);
	Record.AtlasRect[2] = static_cast<float>(Tile.Width);
	Record.AtlasRect[3] = static_cast<float>(Tile.Height);
	Record.Meta[0]      = Tile.Width;
}

/// @brief Maps an OBJECT-LOCAL vector (normal or offset) into WORLD space through one card's world basis.
/// This is the CPU mirror of the GLSL `SurfaceCacheCardWorldVector`, and it is the exact inverse of the
/// decomposition the capture used: the local vector is first expressed in the canonical card basis, then
/// rebuilt on the card's orthonormal world basis (with the X component negated for a mirrored instance).
/// For a rigid transform it is exactly `LocalToWorld * Vector`; under a non-uniform scale it is the
/// orthogonalized form `TLumenCardOBB::Transform` produces, which is why the card stays well defined when
/// the object is scaled.
[[nodiscard]] inline FVec3 TransformCardLocalVectorToWorld(const FSurfaceCacheCardGpu& Record,
	const FVec3& LocalVector) noexcept
{
	FVec3 AxisX{ 1.0f, 0.0f, 0.0f };
	FVec3 AxisY{ 0.0f, 1.0f, 0.0f };
	FVec3 AxisZ{ 0.0f, 0.0f, 1.0f };
	GetCardDirectionBasis(static_cast<ESurfaceCardDirection>(Record.Meta[1]), AxisX, AxisY, AxisZ);
	const float Flip = ((Record.Meta[3] & static_cast<std::uint32_t>(ESurfaceCacheCardFlags::AxisXFlipped))
						   != 0u)
		? -1.0f
		: 1.0f;
	const FVec3 CardSpace{ Flip * LocalVector.Dot(AxisX), LocalVector.Dot(AxisY),
		LocalVector.Dot(AxisZ) };
	const FVec3 WorldAxisX{ Record.WorldAxisXExtentX[0], Record.WorldAxisXExtentX[1],
		Record.WorldAxisXExtentX[2] };
	const FVec3 WorldAxisY{ Record.WorldAxisYExtentY[0], Record.WorldAxisYExtentY[1],
		Record.WorldAxisYExtentY[2] };
	const FVec3 WorldAxisZ{ Record.WorldAxisZ[0], Record.WorldAxisZ[1], Record.WorldAxisZ[2] };
	return WorldAxisX * CardSpace.X + WorldAxisY * CardSpace.Y + WorldAxisZ * CardSpace.Z;
}

/// @brief The WORLD-space unit normal of an object-local normal under one card's world basis.
[[nodiscard]] inline FVec3 TransformCardLocalNormalToWorld(const FSurfaceCacheCardGpu& Record,
	const FVec3& LocalNormal) noexcept
{
	const FVec3 Normalized = LocalNormal.Normalized();
	const FVec3 World = TransformCardLocalVectorToWorld(Record, Normalized);
	const FVec3 Unit = World.Normalized();
	if (Unit.LengthSq() > 0.0f)
	{
		return Unit;
	}
	const FVec3 Fallback{ Record.WorldAxisZ[0], Record.WorldAxisZ[1], Record.WorldAxisZ[2] };
	const FVec3 FallbackUnit = Fallback.Normalized();
	return (FallbackUnit.LengthSq() > 0.0f) ? FallbackUnit : FVec3{ 0.0f, 0.0f, 1.0f };
}

/// @brief The per-frame lighting the compute relight consumes (the plan's `FSurfaceCacheLightingParams`).
///
/// `SunColorHdr` already carries the intensity (a caller multiplies the radiance of the sun by its
/// brightness before handing it over), which keeps the shader's lighting arithmetic to one multiply.
struct FSurfaceCacheLightingParams
{
	FVec3 SunDirection{ 0.3f, 0.8f, 0.5f };   ///< unit vector TOWARDS the sun
	FVec3 SunColorHdr{ 3.0f, 2.9f, 2.7f };    ///< HDR sun radiance (intensity folded in)
	FVec3 SkyAmbientColor{ 0.25f, 0.30f, 0.42f }; ///< hemispheric ambient (N.y = 1 gets the full term)
	float BounceFactor = 0.15f;               ///< multi-bounce gain (1 + BounceFactor multiplies the sum)
	/// @brief The temporal blend weight: `1` = snap to the new frame, `0` = never move.
	///
	/// An EXPLICIT value below `1` is honored exactly (`mix(Previous, Target, Hysteresis)`); it is a
	/// caller-owned EMA and no internal heuristic may turn it into a snap. Only the DEFAULT (`1`, "full
	/// trust in the new frame") hands the temporal policy to the SC-10 second moment, which is what decides
	/// between "this is accumulation noise, average it" and "the lighting really changed, snap". See
	/// `FSurfaceCacheHistoryParams`.
	float TemporalHysteresis = 1.0f;
};

static_assert(std::is_trivially_copyable_v<FSurfaceCacheLightingParams>,
	"the lighting block crosses the DLL boundary as a plain value");

/// @brief The exact lighting the relight kernel computes for ONE texel, in WORLD space (SC-01).
///
/// This is the CPU twin of `KSurfaceCacheRelightGlsl` (minus the temporal EMA, which is a per-texel
/// history read and is `mix(Previous, Target, Hysteresis)` by definition):
///
///   `Direct  = SunColorHdr * max(dot(WorldN, L), 0)`
///   `Ambient = SkyAmbientColor * (0.5 + 0.5 * WorldN.y)`
///   `Target  = Albedo * (Direct + Ambient) * (1 + BounceFactor)`
///
/// `WorldN` is a WORLD normal, so a rotated instance lights differently and a rotation of the OBJECT by
/// `R` with a rotation of `L` by the same `R` reproduces the same radiance -- which is exactly the
/// invariant the 8-transform oracle asserts (`|rotated - reference| <= 1e-3`).
[[nodiscard]] inline FVec3 EvaluateSurfaceCacheRelight(const FSurfaceCacheLightingParams& Params,
	const FVec3& WorldNormal, const FVec3& Albedo) noexcept
{
	const FVec3 Light = Params.SunDirection.Normalized();
	const FVec3 Normal = WorldNormal.Normalized();
	const float NdotL = (std::max)(0.0f, Normal.Dot(Light));
	const float Sky = 0.5f + 0.5f * Normal.Y;
	const float Gain = 1.0f + Params.BounceFactor;
	FVec3 Result;
	Result.X = Albedo.X * (Params.SunColorHdr.X * NdotL + Params.SkyAmbientColor.X * Sky) * Gain;
	Result.Y = Albedo.Y * (Params.SunColorHdr.Y * NdotL + Params.SkyAmbientColor.Y * Sky) * Gain;
	Result.Z = Albedo.Z * (Params.SunColorHdr.Z * NdotL + Params.SkyAmbientColor.Z * Sky) * Gain;
	return Result;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4b) W3-2 / SC-07 + SC-10: the shadowing and temporal-history tuning (declared BEFORE `Config`, which
//     embeds both by value)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief How a card texel is shadow-tested against the sun and the optional local lights (SC-07).
///
/// The three bias knobs are the two UE 5.6 routines the relight shader uses verbatim:
///   - `CardShadowBias`        the `BiasValue` of `GetCardBiasForShadowing` (`LumenSceneLighting.ush:26-31`),
///   - `HeightfieldBiasScale`  the `SurfaceBias` of `CalculateDistanceBasedHeightfieldBias` (`:17-24`),
///   - `MaxTraceDistance`      the SDF marching budget (a trace that runs out of steps is treated as
///                             UNOCCLUDED, so a missing / stale clipmap degrades to "no shadow", never to
///                             "everything in shadow").
struct FSurfaceCacheShadowParams
{
	/// @brief `GetCardBiasForShadowing`'s `BiasValue`: the ray start offset along the light direction.
	float         CardShadowBias = 0.5f;
	/// @brief `CalculateDistanceBasedHeightfieldBias`'s `SurfaceBias` (multiplied by the camera distance).
	float         HeightfieldBiasScale = 0.0f;
	/// @brief How far the SDF trace may march before it is declared a miss (`GetCardWorldPositionForShadowing`).
	float         MaxTraceDistance = 600.0f;
	/// @brief Sphere-trace step multiplier (`1` = the conservative SDF step, `< 1` = more steps, fewer leaks).
	float         TraceStepScale = 1.0f;
	/// @brief Hard cap on marching steps per texel per light (`0` = use the shader's own default).
	std::uint32_t MaxTraceSteps = 24;
	/// @brief `false` = sun shadows are skipped entirely (the W2 code path, bit-exact).
	bool          bEnableSunShadow = true;
	/// @brief `false` = the SDF clipmap is never sampled (only the optional shadow map is used).
	bool          bEnableSdfOcclusion = true;
	/// @brief `true` = the 7-bit shadow factor is written to the mask tiles and consumed by the relight.
	bool          bWriteShadowMask = true;
};

static_assert(std::is_trivially_copyable_v<FSurfaceCacheShadowParams>,
	"the shadow tuning crosses the DLL boundary as a plain value");

/// @brief SC-07: `GetCardBiasForShadowing`, ported 1:1 from UE 5.6.
///
/// Ported from UE 5.6: `Engine/Shaders/Private/Lumen/LumenSceneLighting.ush:26-31`
///
///   `SurfaceBias            = BiasValue`
///   `SlopeScaledSurfaceBias = 2 * BiasValue`
///   `return SurfaceBias + SlopeScaledSurfaceBias * saturate(1 - dot(L, N))`
///
/// A FIXED bias is what produces the shadow acne stripes the gap report calls out: at a grazing angle the
/// ray start is far too close to the surface (the along-normal clearance it needs is `bias / |N.L|`), so
/// the trace immediately re-hits the caster. The slope term compensates exactly that, which is why the
/// bilinear weight is `2 * bias` and not a hand-tuned fudge.
///
/// @param LightDotNormal `dot(L, N)` with BOTH unit (`L` towards the light).
/// @param BiasValue      The base bias in world units (`FSurfaceCacheShadowParams::CardShadowBias`).
[[nodiscard]] inline float ComputeCardBiasForShadowing(float LightDotNormal, float BiasValue) noexcept
{
	const float SurfaceBias = (std::isfinite(BiasValue) ? (std::max)(0.0f, BiasValue) : 0.0f);
	const float SlopeScaled = 2.0f * SurfaceBias;
	const float Saturated   = (std::max)(0.0f, (std::min)(1.0f - (std::isfinite(LightDotNormal)
			? LightDotNormal : 1.0f), 1.0f));
	return SurfaceBias + SlopeScaled * Saturated;
}

/// @brief SC-07: `CalculateDistanceBasedHeightfieldBias`, ported 1:1 from UE 5.6.
///
/// Ported from UE 5.6: `Engine/Shaders/Private/Lumen/LumenSceneLighting.ush:17-24`
///
///   `Bias = clamp(SurfaceBias * DistanceToCamera, 0.01, 100)`
///
/// The clamp is load-bearing: a zero `SurfaceBias` would otherwise disable the bias entirely and a huge
/// distance would push the ray start past the whole occluder (the "no shadow in the far field" bug).
[[nodiscard]] inline float ComputeCardDistanceBasedHeightfieldBias(float SurfaceBias,
	float DistanceToCamera) noexcept
{
	const float Bias     = (std::isfinite(SurfaceBias) ? (std::max)(0.0f, SurfaceBias) : 0.0f);
	const float Distance = (std::isfinite(DistanceToCamera) ? (std::max)(0.0f, DistanceToCamera) : 0.0f);
	return (std::max)(0.01f, (std::min)(Bias * Distance, 100.0f));
}

/// @brief SC-10: the per-card temporal accumulation tuning (`NumFramesAccumulated` + `SecondMoment`).
///
/// The accumulation is a running mean / running second moment, and the weight the CURRENT frame gets is a
/// function of how far `Target` is from that mean measured in standard deviations:
///
///   `BaseWeight = 1 / (NumFramesAccumulated + 1)`            (an exact running mean)
///   `Sigma      = sqrt(max(E[x^2] - E[x]^2, 0))`             (from the RG16F second moment)
///   `Motion     = saturate(|Target - Mean| / (Kappa * Sigma + eps))`
///   `Alpha      = clamp(mix(BaseWeight, 1, Motion), Min, Max)`
///   `Mean'      = mix(Mean, Target, Alpha)`; `M2' = mix(M2, Target^2, Alpha)`; `N' = min(N + 1, Max)`
///
/// Why that is the ghost-free answer to "the sun rotated 90 degrees": a lighting change makes
/// `|Target - Mean|` huge relative to `Sigma`, so `Motion` saturates to 1 and `Alpha` to `Max` (a snap),
/// while a converged texel keeps `Alpha ~ BaseWeight` and therefore averages the noise away. `Min` is the
/// floor that stops a very old texel from freezing, `Max` the ceiling that keeps the response bounded.
struct FSurfaceCacheHistoryParams
{
	/// @brief The accumulation ceiling (`UE` uses 8..16; `0` disables the counter and forces `BaseWeight = 1`).
	std::uint32_t MaxFramesAccumulated = 16;
	/// @brief How many standard deviations count as "a big change" (the Chebyshev rejection width).
	float         VarianceKappa = 2.0f;
	/// @brief Floor of the instantaneous weight (never freeze a texel completely).
	float         MinInstantWeight = 0.05f;
	/// @brief Ceiling of the instantaneous weight (`1` = a full snap, the ghost-free escape hatch).
	float         MaxInstantWeight = 1.0f;
	/// @brief Clamp applied when the second moment is written (`RG16F` saturates at 65504).
	float         SecondMomentMax = 256.0f;
	/// @brief `false` = the W2 single-EMA path (`mix(Previous, Target, Hysteresis)`), bit-exact.
	bool          bEnableSecondMoment = true;
};

static_assert(std::is_trivially_copyable_v<FSurfaceCacheHistoryParams>,
	"the history tuning crosses the DLL boundary as a plain value");

/// @brief The one-texel temporal state (the CPU twin of the three history images).
struct FSurfaceCacheHistoryState
{
	FVec3         Mean{};                       ///< `E[radiance]` (the radiance atlas of the previous frame)
	/// @brief `E[luma^2]`: the second moment of the luminance (`SecondMoment.r`).
	float         SecondMoment = 0.0f;
	/// @brief `E[max(r,g,b)^2]`: the worst-channel moment, so a hue-only change is still detected
	///        (`SecondMoment.g`).
	float         SecondMomentMaxChannel = 0.0f;
	std::uint32_t NumFramesAccumulated = 0;     ///< `0` = no history at all (the freshly captured state)
};

static_assert(std::is_trivially_copyable_v<FSurfaceCacheHistoryState>,
	"the history state is a plain value: it is copied per texel by the CPU oracle");

/// @brief The Rec.709 luminance the second moment is measured on.
[[nodiscard]] inline float ComputeSurfaceCacheLuminance(const FVec3& Radiance) noexcept
{
	return 0.2126f * Radiance.X + 0.7152f * Radiance.Y + 0.0722f * Radiance.Z;
}

/// @brief `max(r, g, b)` — the channel the `SecondMoment.g` moment tracks.
[[nodiscard]] inline float ComputeSurfaceCacheMaxChannel(const FVec3& Radiance) noexcept
{
	return (std::max)(Radiance.X, (std::max)(Radiance.Y, Radiance.Z));
}

/// @brief SC-10: the instantaneous weight this frame's `Target` deserves (see `FSurfaceCacheHistoryParams`).
[[nodiscard]] inline float ComputeSurfaceCacheHistoryInstantWeight(const FSurfaceCacheHistoryState& State,
	const FVec3& Target, const FSurfaceCacheHistoryParams& Params) noexcept
{
	const std::uint32_t Accumulated = State.NumFramesAccumulated;
	const std::uint32_t MaxFrames   = (Params.MaxFramesAccumulated == 0u) ? 1u : Params.MaxFramesAccumulated;
	const float Base = 1.0f / (static_cast<float>((std::min)(Accumulated, MaxFrames)) + 1.0f);

	if (!Params.bEnableSecondMoment || Accumulated == 0u)
	{
		// No history (or the W2 EMA path): the target IS the answer.
		return (std::max)(0.0f, (std::min)(1.0f, Params.MaxInstantWeight));
	}

	const float MeanLuma = ComputeSurfaceCacheLuminance(State.Mean);
	const float TargetLuma = ComputeSurfaceCacheLuminance(Target);
	const float MeanSecond = (std::max)(0.0f, State.SecondMoment);
	const float Variance   = (std::max)(0.0f, MeanSecond - MeanLuma * MeanLuma);
	const float Sigma      = std::sqrt(Variance);
	const float Kappa      = (Params.VarianceKappa > 0.0f) ? Params.VarianceKappa : 1.0f;
	const float Deviation  = std::fabs(TargetLuma - MeanLuma);
	const float Motion     = (std::max)(0.0f, (std::min)(Deviation / (Kappa * Sigma + 1.0e-4f), 1.0f));

	const float Mixed = Base + (1.0f - Base) * Motion;
	const float MinWeight = (std::max)(0.0f, (std::min)(Params.MinInstantWeight, 1.0f));
	const float MaxWeight = (std::max)(MinWeight, (std::min)(Params.MaxInstantWeight, 1.0f));
	return (std::max)(MinWeight, (std::min)(Mixed, MaxWeight));
}

/// @brief SC-10: advances one texel's history by one frame (the exact CPU twin of the GLSL kernel).
[[nodiscard]] inline FSurfaceCacheHistoryState UpdateSurfaceCacheHistory(
	const FSurfaceCacheHistoryState& State, const FVec3& Target,
	const FSurfaceCacheHistoryParams& Params) noexcept
{
	const float Alpha = ComputeSurfaceCacheHistoryInstantWeight(State, Target, Params);

	FSurfaceCacheHistoryState Next;
	Next.Mean.X = State.Mean.X + (Target.X - State.Mean.X) * Alpha;
	Next.Mean.Y = State.Mean.Y + (Target.Y - State.Mean.Y) * Alpha;
	Next.Mean.Z = State.Mean.Z + (Target.Z - State.Mean.Z) * Alpha;

	const float Luma      = ComputeSurfaceCacheLuminance(Target);
	const float MaxChan   = ComputeSurfaceCacheMaxChannel(Target);
	const float Moment    = Luma * Luma;
	const float MomentMax = MaxChan * MaxChan;
	const float Clamp     = (Params.SecondMomentMax > 0.0f) ? Params.SecondMomentMax : 256.0f;
	Next.SecondMoment = (std::max)(0.0f, (std::min)(
		State.SecondMoment + (Moment - State.SecondMoment) * Alpha, Clamp));
	Next.SecondMomentMaxChannel = (std::max)(0.0f, (std::min)(
		State.SecondMomentMaxChannel + (MomentMax - State.SecondMomentMaxChannel) * Alpha, Clamp));

	const std::uint32_t MaxFrames = (Params.MaxFramesAccumulated == 0u) ? 1u : Params.MaxFramesAccumulated;
	Next.NumFramesAccumulated = (std::min)(State.NumFramesAccumulated + 1u, MaxFrames);
	return Next;
}

/// @brief What `Initialize` creates: the physical atlas budget, the relight slice, the sky cube.
struct FSurfaceCacheConfig
{
	std::uint32_t AtlasSize = 512;              ///< physical atlas edge (power of two)
	std::uint32_t MinBlockSize = KSurfaceCardMinResolution; ///< smallest buddy leaf
	std::uint32_t MaxCards = KSurfaceCacheMaxCards; ///< SSBO card budget
	std::uint32_t MaxCardResolution = KSurfaceCardMaxResolution; ///< resolution ceiling
	/// @brief How many cards ONE relight pass may refresh (the temporal budget).
	///
	/// A pass covers a HARD window of `MaxRelightCardsPerFrame` consecutive card-table SLOTS starting at
	/// `FSurfaceCacheStats::RelightCursor` (wrapping round the table, the cursor advanced by the slice). An
	/// empty slot consumes its slice, so `Stats.RelitCards` is a real per-pass observable: after N calls
	/// with a `1`-card budget it has grown by the number of LIVE cards among the N slots swept, never by N.
	/// The 16 distance buckets only ORDER the tiles inside the window (nearest first).
	std::uint32_t MaxRelightCardsPerFrame = 8;
	float         DepthTolerance = 0.02f;       ///< the anti-leak gate width, in card-local depth units
	std::uint32_t SkyCubeSize = 32;             ///< cube face edge (power of two)
	bool          bEnableSkyCube = true;

	// ── SC-02 / SC-03: the page table ────────────────────────────────────────────────────────────
	//
	// The physical atlas is carved into `AtlasSize / 128` squared PAGES, and a card sub-allocates a
	// `2^ResLevel` tile inside one page. `FBinaryHeapPageAllocator` (Wave 1 / W1-3, `StreamingCore`)
	// owns the page slots, so residency is O(log N) and has the 15-frame hysteresis band instead of the
	// pre-SC-02 "scan every buddy block" eviction. The pre-SC-02 buddy allocator survives as the
	// header-only `FBinaryBuddyAtlas` VALUE type (it is what the W0 regressions drive directly), but the
	// service itself is page-based -- there is no second residency mode to configure.

	/// @brief Frames a page is protected from eviction after its last use (UE's 15-frame band).
	std::uint32_t PageFreeThreshold = 15u;
	/// @brief How many card RESIZES one frame may commit (the SC-02 promotion/demotion budget).
	std::uint32_t ResLevelChangeBudget = 8u;
	/// @brief The distance -> ResLevel tuning (see `FSurfaceCardResolutionParams`).
	FSurfaceCardResolutionParams CardResolution{};
	/// @brief `false` = every card keeps the resolution `BuildMeshCards` chose (the pre-SC-02 rule).
	bool          bEnableDistanceResLevel = true;

	// ── SC-08: the capture encoding ──────────────────────────────────────────────────────────────

	/// @brief Which G-Buffer encoding the atlases are created for (`Legacy` keeps R8 depth / RGBA8 only).
	ESurfaceCacheCaptureEncodingType CaptureEncoding = ESurfaceCacheCaptureEncodingType::Legacy;
	/// @brief SC-08: also create the emissive atlas (`SqrtAlbedo` only; `true` by default there).
	bool          bEnableEmissiveAtlas = true;

	// ── W3-2 / SC-07: tile dispatch, local lights, real shadow occlusion ────────────────────────

	/// @brief The per-frame ceiling on the CARD TILE list (the relight's dispatch unit).
	///
	/// One tile is `8 x 8` texels, so a full-resolution (`128`) card is `16 x 16 == 256` tiles. The ceiling
	/// is what makes the dispatch bounded even when the refresh budget is large: the tile list is built
	/// NEAREST-BUCKET-FIRST, so truncating it drops the far cards and never the near ones.
	std::uint32_t MaxCardTilesPerFrame = 4096u;
	/// @brief How many lights one tile's shadow mask covers (`4 / 8 / 16 / 32`, UE's `MaxLightsPerTile`).
	///
	/// The shadow-mask buffer is `Tiles * LightsPerTile * 16 dwords * 4 B`, i.e. `64 B` per (tile, light):
	/// at `64` cards x `256` tiles x `4` lights that is 4 MiB. Slot 0 of every tile is ALWAYS the sun (it
	/// comes from `FSurfaceCacheLightingParams`, so the existing sun API is untouched), slots `1..N-1` are
	/// the first `N-1` entries of the local-light array.
	std::uint32_t LightsPerTile = 4u;
	/// @brief The local-light array capacity (`FSurfaceCacheLightGpu` records, 64 B each).
	std::uint32_t MaxLocalLights = 16u;
	/// @brief `false` = the W2 kernel (no shadow term at all), byte-identical dispatch and output.
	bool          bEnableSunShadow = true;
	/// @brief `false` = never sample the SDF clipmap even when `GetVoxelSDF()` answers a valid cascade.
	bool          bEnableSdfOcclusion = true;

	// ── W3-2 / SC-10: real 1-bounce GI, history second moment, sky SH ──────────────────────────

	/// @brief `true` (the default) = the real 1-bounce hemisphere gather replaces the `BounceFactor` gain.
	///
	/// `false` keeps the pre-W3-2 contract exactly: `Target = Albedo * (Direct + Ambient) * (1 + Bounce)`.
	/// That is what lets the eight-transform SC-01 oracle keep grading `EvaluateSurfaceCacheRelight` with
	/// the same numbers it always did, while the DEFAULT pipeline gets the measured bounce instead.
	bool          bEnableIndirect1Bounce = true;
	/// @brief Deterministic hemisphere directions one texel gathers per frame (`1..9`, `5` is the default).
	///
	/// The tap count is the indirect light's cost knob, not its quality knob alone: the DIRECTIONS are a
	/// fixed cosine-weighted quadrature and the per-texel rotation is an interleaved-gradient hash of
	/// `(texel, frame)`, so `N` taps with a per-frame rotation converge to the same integral with `1/N`
	/// the variance — determinism comes from the hash, never from a random number generator.
	std::uint32_t IndirectDirectionCount = 5u;
	/// @brief How far each bounce ray reaches, as a multiple of the card's smallest world half extent.
	float         IndirectTraceScale = 0.5f;
	/// @brief `true` = the sky ambient is the baked 9-coefficient SH; `false` = the constant `SkyAmbient`.
	bool          bEnableSkySh = true;
	/// @brief The 1-bounce gain (the old `BounceFactor` semantics, now applied to MEASURED light).
	float         IndirectBounceGain = 1.0f;
	/// @brief SC-10: the temporal accumulation tuning (see `FSurfaceCacheHistoryParams`).
	FSurfaceCacheHistoryParams History{};
	/// @brief SC-07: the shadow bias / trace tuning (see `FSurfaceCacheShadowParams`).
	FSurfaceCacheShadowParams  Shadow{};

	/// @brief `true` = bake a full mip chain into the sky `TextureCube` (SC-13 / roughness-aware consumers).
	bool          bEnableSkyCubeMips = true;

	// ── W3-2 / SC-13: feedback budget + the optional octahedral radiance-cache layer ────────────
	//
	// `MaxRelightCardsPerFrame` (declared above) is the SLICE: the relight cursor walks the card table and
	// each pass covers the next `N` slots. The 16 exponential distance buckets decide the ORDER inside that
	// slice (a bucket-0 card is dispatched before a bucket-15 one), and `Stats.FeedbackBudgetCuts` reports
	// how many live cards the slice left out -- so the far field is observable but can never reorder the
	// cursor, which would make `Stats.RelitCards` a meaningless counter.

	/// @brief The minimum hit count a feedback record needs before it is worth a refresh (UE's `16`).
	std::uint32_t FeedbackMinPageHits = 16u;
	/// @brief How many feedback records arrive per frame at most (`0` = the CPU path's own vector size).
	std::uint32_t MaxFeedbackEntriesPerFrame = 4096u;
	/// @brief `true` = the octahedral probe grid is maintained as a RadianceCache interpolation layer.
	bool          bEnableRadianceCache = true;
};

/// @brief Where one card lives in the page table (SC-02), published for tests + tooling.
struct FSurfaceCacheCardPage
{
	std::uint32_t ObjectId  = KSurfaceCacheInvalidIndex;
	std::uint32_t CardIndex = 0;
	std::uint32_t Slot      = KSurfaceCacheInvalidIndex; ///< index into the card SSBO
	std::uint32_t PhysicalPage = KSurfaceCacheInvalidIndex; ///< page index in the pool
	FSurfaceCacheTexelRect Rect{};                       ///< the card's tile, in atlas texels
	std::uint32_t ResLevelX = KSurfaceCardMinResLevel;
	std::uint32_t ResLevelY = KSurfaceCardMinResLevel;
	/// @brief The ResLevel this card WANTS (from the distance mapping) vs the one it HAS.
	std::uint32_t DesiredResLevel   = KSurfaceCardMaxResLevel;
	std::uint32_t AllocatedResLevel = KSurfaceCardMaxResLevel;
	/// @brief The (penalized) distance the allocation was decided at, and the last request's distance.
	float         AllocatedPriority = 0.0f;
	float         LastRequestDistance = 0.0f;
	/// @brief How many times this card's residency actually MOVED (the SC-02 thrash observable).
	std::uint32_t ResidencyChanges  = 0;
	std::uint64_t LastTouchFrame    = 0;
	bool          bLive = false;
	bool          bPendingResize = false;
};

/// @brief The service's cumulative counters (what a regression asserts against).
struct FSurfaceCacheStats
{
	std::uint32_t ObjectCount = 0;
	std::uint32_t LiveCards   = 0;
	std::uint64_t UploadedCards = 0;   ///< cards whose static G-Buffer was captured
	std::uint64_t UploadBytes   = 0;   ///< bytes of static G-Buffer copied into the atlases
	std::uint64_t UploadBatches = 0;   ///< how many `UploadCardGBuffer` calls were recorded
	std::uint64_t RelightPasses = 0;   ///< how many compute relight passes were recorded
	std::uint64_t RelitCards    = 0;   ///< cumulative cards re-lit (the budget's observable)
	std::uint64_t SkyBakes      = 0;   ///< how many `BakeSkyCubeAndSH` calls landed
	std::uint32_t RelightCursor = 0;   ///< where the next relight slice starts
	std::uint32_t MaxRelightCardsPerFrame = 0;
	std::uint32_t AtlasAllocatedBlocks = 0;
	std::uint32_t AtlasFreeBlocks      = 0;
	std::uint32_t AtlasLargestFreeBlock = 0;
	float         AtlasFragmentationPercent = 0.0f;
	/// @brief How many records in the card table currently carry the `Valid` flag.
	///
	/// It is recomputed from `CardRecords` (never from a running counter), so a regression can assert the
	/// SC-05 invariant directly: `ValidCardRecords == LiveCards` at ALL times, including right after a
	/// refused `RegisterObject` (both must be back to the pre-call value).
	std::uint32_t ValidCardRecords = 0;

	// ── SC-02 / SC-03 / SC-06 page-table + lookup counters ───────────────────────────────────────

	std::uint32_t PhysicalPageCount   = 0; ///< pages the pool owns (`(AtlasSize / 128)^2`)
	std::uint32_t LivePages           = 0; ///< pages that currently host at least one card
	std::uint32_t PageSubAllocations  = 0; ///< cards resident in the page pool (== `LiveCards`)
	std::uint32_t PageEvictions       = 0; ///< cards that lost their tile to a newcomer
	/// @brief `PageSubAllocations * tileArea / (LivePages * 128 * 128)` in `[0, 1]`: how tightly the
	///        live pages are packed. This is the "64 cards use 30 % less memory" observable.
	float         PageUtilizationPercent = 0.0f;
	std::uint32_t MeshCardsRecords    = 0; ///< per-object `CardLookup[6]` records with the `Valid` bit
	std::uint32_t ResLevelChanges     = 0; ///< card resizes committed (promote + demote)
	std::uint32_t ResidencyPromotions = 0;
	std::uint32_t ResidencyDemotions  = 0;
	std::uint32_t PendingResizes      = 0; ///< requests still waiting for the per-frame budget
	std::uint64_t DistanceResLevelQueries = 0; ///< how many distance -> ResLevel evaluations ran
	/// @brief Captures whose `Material` `SurfaceCacheCapture` PSO was resolved (the hardware path is
	///        ARMED). The layers are still produced by the CPU rasterizer until the Material plugin
	///        exposes a multi-target capture descriptor, so this counts "the material bridge worked",
	///        not "the pixels came from the GPU".
	std::uint64_t GpuCapturedCards    = 0;
	std::uint64_t CpuCapturedCards    = 0; ///< cards captured by the software rasterizer (the fallback)
	std::uint64_t MaterialPassFallbacks = 0; ///< the hardware path was REQUESTED but could not be taken

	// ── W3-2 / SC-07: tile dispatch, lights, real shadow occlusion ──────────────────────────────

	/// @brief Tiles in LAST frame's list (the dispatch width: `64x` fewer than the pre-W3-2 fixed grid).
	std::uint32_t CardTileCount = 0;
	/// @brief `Sum(ceil(W/8) * ceil(H/8))` over the LIVE cards, i.e. what a full refresh would cost.
	///
	/// The pair (`CardTileCount`, `CardTilesPerFullRefresh`) is the "no 64x empty dispatch" observable: a
	/// 16-texel card contributes FOUR tiles (`2 x 2`), never `256`.
	std::uint32_t CardTilesPerFullRefresh = 0;
	/// @brief Tiles the per-frame ceiling (`MaxCardTilesPerFrame`) refused (never silent: also warned).
	std::uint64_t CardTileTruncations = 0;
	std::uint64_t ShadowMaskPasses    = 0;
	/// @brief Per-texel-per-light shadow-test INVOCATIONS dispatched (the pass's cost observable).
	///
	/// It is `Tiles * LightsPerTile * 64`, i.e. exactly the work the mask pass was launched with -- the
	/// number of tests that actually OCCLUDED is GPU-side state a readback would have to fill, and this
	/// build does not pretend to know it.
	std::uint64_t ShadowTexelTests    = 0;
	std::uint32_t LocalLightCount     = 0;
	/// @brief Frames where the SDF clipmap was unavailable, i.e. the shadow term degraded to "unoccluded".
	std::uint64_t SdfUnavailableFrames = 0;
	std::uint64_t LightsPerTileClamped = 0; ///< lights beyond `LightsPerTile` that got no shadow slot

	// ── W3-2 / SC-10: real 1-bounce GI + history second moment + sky SH ────────────────────────

	std::uint64_t IndirectGathers      = 0; ///< cards whose texels ran the 1-bounce hemisphere gather
	std::uint64_t IndirectTaps         = 0; ///< hemisphere direction taps dispatched (`cards * tiles * 64 * N`)
	std::uint32_t SkyCubeMipLevels     = 0;
	std::uint32_t SkyShEvaluateCalls   = 0; ///< dispatches that ARMED the SH ambient (a sane baked tensor)
	std::uint64_t SkyShAmbientTexels   = 0; ///< texels whose ambient term came from the SH instead of the constant

	// ── W3-2 / SC-13: feedback loop, distance buckets, radiance cache ──────────────────────────

	std::uint64_t FeedbackEntries      = 0; ///< records submitted (before the hit filter)
	std::uint64_t FeedbackAccepted     = 0; ///< records that passed the `FeedbackMinPageHits` gate
	std::uint64_t FeedbackDuplicates   = 0; ///< hits folded into an existing `(Card, ResLevel, Page)` entry
	std::uint64_t FeedbackOverflows    = 0; ///< the dedupe table filled up (never silent)
	std::uint32_t FeedbackUniquePages  = 0; ///< deduped entries of the last submission
	/// @brief Hit count of every 16-bucket distance histogram (`FeedbackBucketCount` per bucket).
	std::uint32_t FeedbackBucketCount[KSurfaceCacheDistanceBucketCount] = {};
	/// @brief The last bucket the budget could afford (`KSurfaceCacheDistanceBucketCount` = nothing fit).
	std::uint32_t FeedbackLastBucket   = KSurfaceCacheDistanceBucketCount;
	std::uint64_t FeedbackBudgetCuts   = 0; ///< requests dropped because their bucket did not fit
	std::uint32_t RefreshRequestCount  = 0; ///< requests the last plan produced
	std::uint64_t RadianceCacheSamples = 0; ///< interpolated radiance-cache taps (the layer is CONSUMED)
	std::uint64_t RadianceCacheMisses  = 0; ///< taps whose parallax correction found no sphere hit

	// ── WAVE 2B / W2B.1: the screen-probe gather + the hybrid reflection ladder ──────────────────

	/// @brief How many SPG dispatch pairs (trace + filter) were recorded.
	std::uint64_t ScreenProbeGatherPasses = 0;
	/// @brief Probes the last pass placed (`ceil(W / 16) * ceil(H / 16)`).
	std::uint32_t ScreenProbeCount        = 0;
	/// @brief Probe rays the last pass traced (`ScreenProbeCount * OctahedronResolution^2`).
	std::uint64_t ScreenProbeTraces       = 0;
	/// @brief The temporal frames the last pass accumulated to (its `max(NumFramesAccumulated)`).
	std::uint32_t ScreenProbeTemporalFrames = 0;
	/// @brief The ladder's per-rung answers of the last pass (they must sum to `ScreenProbeCount`).
	std::uint32_t ScreenProbeScreenHits   = 0;
	std::uint32_t ScreenProbeCardHits     = 0;
	std::uint32_t ScreenProbeSkyHits      = 0;
	std::uint32_t ScreenProbeMisses       = 0;
	/// @brief How many hybrid-reflection passes (trace + temporal) were recorded.
	std::uint64_t ReflectionPasses        = 0;
	/// @brief SSR rays dispatched / hits found (the confidence's denominator and numerator).
	std::uint64_t ReflectionSsrRays       = 0;
	std::uint64_t ReflectionSsrHits       = 0;
	/// @brief Tiles the last classification produced and how many of them were fully `Rough`.
	std::uint32_t ReflectionTileCount     = 0;
	std::uint32_t ReflectionRoughTiles    = 0;
	std::uint32_t ReflectionSmoothTiles   = 0;
	/// @brief The temporal frames the last pass accumulated to (its `max(NumFramesAccumulated)`).
	std::uint32_t ReflectionFramesAccumulated = 0;
};

/// @brief One registered object: its cards, its atlas rects and its object-to-world transform.
struct FSurfaceCacheObject
{
	std::uint32_t              ObjectId = KSurfaceCacheInvalidIndex;
	std::vector<FMeshCardDesc> Cards;
	std::vector<FAtlasRect>    CardRects;
	/// @brief SC-02/SC-09: the SAME tiles as `CardRects`, with both edges (a card may be non-square).
	///
	/// Always the same length as `Cards`. `CardRects[i]` stays the legacy square view (`Size` = the longer
	/// edge) so every existing consumer keeps compiling and behaving; an upload / sampler that needs the
	/// real tile reads this vector.
	std::vector<FSurfaceCacheTexelRect> CardTiles;
	FVec3                      BaseColor{ 0.8f, 0.8f, 0.8f };
	/// @brief Object -> world, as handed to `RegisterObject` (identity when the caller did not say).
	///
	/// It is kept so `UpdateObjectTransform` and every later card-record rebuild use the SAME transform the
	/// registration was accepted with, instead of a stale copy held by the caller.
	FMat4                      LocalToWorld = FMat4::Identity();
	/// @brief SC-06: the object's index in the mesh-cards SSBO (`CardLookup[6]`).
	std::uint32_t              MeshCardsIndex = KSurfaceCacheInvalidIndex;
	/// @brief SC-08: the material instance the GPU capture pass resolves (0/0 = none, CPU capture only).
	std::uint32_t              MaterialInstanceIndex = 0;
	std::uint32_t              MaterialInstanceGeneration = 0;
	/// @brief SC-02: the distance the residency of this object was last requested at.
	float                      ViewerDistance = 0.0f;
	bool                       bMostlyTwoSided = false;
};

/// @brief What `RegisterObject` needs (the card set a `BuildMeshCards` call produced).
struct FSurfaceCacheObjectDesc
{
	std::vector<FMeshCardDesc> Cards;
	FVec3                      BaseColor{ 0.8f, 0.8f, 0.8f };
	/// @brief Object -> world, applied to every card to build the world-space half of its GPU record.
	///
	/// Default = the IDENTITY matrix, which is exactly what a caller that only knew about object-local
	/// cards used to get: world axes equal local ones, `bAxisXFlipped == false`, so nothing about an
	/// existing call site changes. A caller that moves / rotates / mirrors / non-uniformly scales the
	/// object hands the same matrix it uses for its model draw here, and the relight then evaluates direct
	/// light and the sky dome in world space (SC-01).
	FMat4                      LocalToWorld = FMat4::Identity();
	/// @brief Evict the least recently used card of ANOTHER object when the atlas is full.
	bool                       bAllowEviction = true;
	/// @brief SC-02: the distance the camera is at, for the distance -> ResLevel mapping.
	///
	/// `0` (the default) means "no camera": the card keeps the resolution `BuildMeshCards` chose and the
	/// residency is the pre-SC-02 fixed one, which is what keeps every existing call site byte-identical.
	/// A positive distance enables `ComputeCardDistanceResolution` + the reallocation hysteresis.
	float                      ViewerDistance = 0.0f;
	/// @brief SC-08: bind a Material instance so the capture can run the real `SurfaceCacheCapture` pass.
	///
	/// The pair is `FMaterialInstanceHandle`'s `{Index, Generation}` (kept as two plain integers so this
	/// header needs no `Material` include). `Generation == 0` = no material: the CPU software capture is
	/// used, which is the only path in a cook / CLI / headless process.
	std::uint32_t              MaterialInstanceIndex = 0;
	std::uint32_t              MaterialInstanceGeneration = 0;
	/// @brief SC-11: announce a two-sided asset (foliage / cloth) so both facings get cards.
	bool                       bMostlyTwoSided = false;
	const char*                DebugName      = nullptr;
};

/// @brief The captured static G-Buffer of ONE card: tightly packed rows, the card's own resolution.
///
/// Formats in the `Legacy` encoding (they mirror the atlases exactly):
///   - `Albedo`: `Width * Height * 4` bytes, `R8G8B8A8_UNorm`;
///   - `Normal`: `Width * Height * 4` bytes, `R8G8B8A8_UNorm`, `xyz` = normal * 0.5 + 0.5, `w` = coverage;
///   - `Depth` : `Width * Height * 1` byte,  `R8_UNorm`, the FRONT-MOST card-local depth.
///
/// Formats in the `SqrtAlbedo` encoding (SC-08), which is a SUPERSET of the three above:
///   - `Albedo`  : `RGBA8`, `rgb = sqrt(albedo)`, `a = Opacity` (0..1);
///   - `Normal`  : `RGBA8`, `xy = n.xy * 0.5 + 0.5` (2 channels), `w = bValid` (`255` / `0`);
///   - `Depth`   : the `R8_UNorm` MIRROR of `Depth16` (kept so an `R8_UNorm` atlas still uploads);
///   - `Depth16` : `Width * Height * 2` bytes, **binary16 bits** (`R16_SFloat`), `1.0` = no surface;
///   - `Opacity` : `Width * Height * 1` byte (the same value as `Albedo.a`, for a dedicated opacity
///                 atlas / an alpha-masked card);
///   - `Emissive`: `Width * Height * 4` bytes, `RGBA8` linear emissive (`LumenCardBasePass.ush:151`).
///
/// The two extra "empty" invariants of the `SqrtAlbedo` encoding are what make a hole in a card free:
/// `Normal.w == 0` AND `Depth16 == 1.0`. A consumer that honours `w` alone already gets "weight 0".
struct FMeshCardGBuffer
{
	std::uint32_t             Width  = 0;
	std::uint32_t             Height = 0;
	std::vector<std::uint8_t> Albedo;
	std::vector<std::uint8_t> Normal;
	std::vector<std::uint8_t> Depth;
	/// @brief `SqrtAlbedo` only: the 16-bit depth (`R16_SFloat` bits), `1.0` = no surface.
	std::vector<std::uint16_t> Depth16;
	/// @brief `SqrtAlbedo` only: one opacity byte per texel (`0` = a hole, `255` = fully opaque).
	std::vector<std::uint8_t> Opacity;
	/// @brief `SqrtAlbedo` only: linear RGBA8 emissive (`rgb` emissive, `a` = 255 where covered).
	std::vector<std::uint8_t> Emissive;
	/// @brief Which of the two layouts this buffer follows (decides the atlas formats an upload targets).
	ESurfaceCacheCaptureEncodingType Encoding = ESurfaceCacheCaptureEncodingType::Legacy;

	[[nodiscard]] bool IsValid() const noexcept
	{
		if (Width == 0u || Height == 0u)
		{
			return false;
		}
		const std::size_t Pixels = static_cast<std::size_t>(Width) * Height;
		if (Albedo.size() != Pixels * 4u || Normal.size() != Pixels * 4u || Depth.size() != Pixels)
		{
			return false;
		}
		if (Encoding == ESurfaceCacheCaptureEncodingType::SqrtAlbedo && Depth16.size() != Pixels)
		{
			return false;
		}
		if (!Opacity.empty() && Opacity.size() != Pixels)
		{
			return false;
		}
		if (!Emissive.empty() && Emissive.size() != Pixels * 4u)
		{
			return false;
		}
		return true;
	}

	[[nodiscard]] std::size_t GetAlbedoBytes() const noexcept
	{
		return Albedo.size();
	}

	/// @brief Total bytes of every layer this buffer carries (what `Stats.UploadBytes` accounts for).
	[[nodiscard]] std::size_t GetTotalBytes() const noexcept
	{
		return Albedo.size() + Normal.size() + Depth.size()
			+ Depth16.size() * sizeof(std::uint16_t) + Opacity.size() + Emissive.size();
	}
};

/// @brief What `CaptureCardGBuffer` needs: the mesh plus the card to rasterize.
struct FMeshCardGBufferDesc
{
	std::span<const FVec3>         Positions;
	std::span<const FVec3>         Normals;
	std::span<const std::uint32_t> Indices;
	FMeshCardDesc                  Card;
	FVec3                          BaseColor{ 0.8f, 0.8f, 0.8f };
	/// @brief Constant emissive the software capture writes (`SqrtAlbedo` encoding only).
	FVec3                          Emissive{ 0.0f, 0.0f, 0.0f };
	/// @brief Constant opacity the software capture writes (`SqrtAlbedo` encoding only, `1` = solid).
	float                          Opacity = 1.0f;
	/// @brief `true` = admit both facings (foliage / cloth); `false` = the one-sided `dot > 0` test.
	bool                           bTwoSided = false;
	/// @brief Which encoding to produce. `Legacy` reproduces the W0 buffer byte for byte.
	ESurfaceCacheCaptureEncodingType Encoding = ESurfaceCacheCaptureEncodingType::Legacy;
};

// ── The SC-08 codec: the exact CPU mirror of what the capture stores and the relight decodes ──────

/// @brief `sqrt` PRE-encoding of an albedo channel (UE `LumenCardBasePass.ush:148`).
///
/// The inverse of `DecodeSurfaceCardSqrtAlbedo`. The point is bit BUDGET: an 8-bit linear channel wastes
/// most of its codes on the highlights a diffuse surface rarely has, while `sqrt` distributes them
/// geometrically, so a `0.02` albedo keeps ~3x more distinct codes than it does linearly.
[[nodiscard]] inline float EncodeSurfaceCardSqrtAlbedo(float LinearValue) noexcept
{
	return std::sqrt((std::max)(0.0f, std::isfinite(LinearValue) ? LinearValue : 0.0f));
}

/// @brief Squares a stored `sqrt(albedo)` channel back to linear (`LumenCardBasePass` sampling side).
[[nodiscard]] inline float DecodeSurfaceCardSqrtAlbedo(float EncodedValue) noexcept
{
	const float Clamped = (std::max)(0.0f, (std::min)(std::isfinite(EncodedValue) ? EncodedValue : 0.0f,
		1.0f));
	return Clamped * Clamped;
}

/// @brief Rebuilds a unit normal from the TWO stored channels (`xy` in `[-1, 1]`).
///
/// UE stores `CardSpaceNormal.xy * 0.5 + 0.5` and reconstructs `z = sqrt(1 - x^2 - y^2)`; the sign of
/// `z` is always the card's outward axis, because a card captures the surface that faces it. A vector
/// that left the unit disc (a quantization artifact) is renormalized in `xy` instead of producing a NaN.
[[nodiscard]] inline FVec3 DecodeSurfaceCardTwoChannelNormal(float EncodedX, float EncodedY) noexcept
{
	float X = (std::max)(-1.0f, (std::min)((std::isfinite(EncodedX) ? EncodedX : 0.5f) * 2.0f - 1.0f, 1.0f));
	float Y = (std::max)(-1.0f, (std::min)((std::isfinite(EncodedY) ? EncodedY : 0.5f) * 2.0f - 1.0f, 1.0f));
	const float LengthSq = X * X + Y * Y;
	if (LengthSq > 1.0f)
	{
		const float Inverse = 1.0f / std::sqrt(LengthSq);
		X *= Inverse;
		Y *= Inverse;
	}
	const float Z = std::sqrt((std::max)(0.0f, 1.0f - X * X - Y * Y));
	return FVec3{ X, Y, Z };
}

/// @brief `true` for a finite value in `[0, 1]` (the domain every unorm quantizer needs).
[[nodiscard]] inline bool IsSurfaceCardUnorm(float Value) noexcept
{
	return std::isfinite(Value) && Value >= 0.0f && Value <= 1.0f;
}

/// @brief IEEE-754 binary16 encoding of a float (the `R16_SFloat` depth atlas stores these bits).
///
/// A self-contained round-to-nearest-even conversion with the four documented edge cases (subnormal,
/// overflow to infinity, NaN, signed zero). It is the same arithmetic every GPU uses for a
/// `float16_t` store, which is what makes a CPU-captured depth byte-comparable with a GPU-captured one.
[[nodiscard]] inline std::uint16_t EncodeSurfaceCardHalf(float Value) noexcept
{
	std::uint32_t Bits = 0u;
	std::memcpy(&Bits, &Value, sizeof(Bits));
	const std::uint32_t Sign = (Bits >> 16u) & 0x8000u;
	const std::uint32_t ExponentField = (Bits >> 23u) & 0xFFu;
	std::uint32_t       Mantissa = Bits & 0x7FFFFFu;
	if (ExponentField == 0xFFu)
	{
		return static_cast<std::uint16_t>(Sign | 0x7C00u | ((Mantissa != 0u) ? 0x0200u : 0u));
	}
	std::int32_t Exponent = static_cast<std::int32_t>(ExponentField) - 127 + 15;
	if (Exponent >= 31)
	{
		return static_cast<std::uint16_t>(Sign | 0x7C00u);
	}
	if (Exponent <= 0)
	{
		if (Exponent < -10)
		{
			return static_cast<std::uint16_t>(Sign);
		}
		Mantissa |= 0x800000u;
		const std::uint32_t Shift  = static_cast<std::uint32_t>(14 - Exponent);
		std::uint32_t       Result = Mantissa >> Shift;
		const std::uint32_t Round  = (Mantissa >> (Shift - 1u)) & 1u;
		Result += Round;
		return static_cast<std::uint16_t>(Sign | Result);
	}
	std::uint32_t Result = Sign | (static_cast<std::uint32_t>(Exponent) << 10u) | (Mantissa >> 13u);
	const std::uint32_t Round = (Mantissa >> 12u) & 1u;
	Result += Round;
	return static_cast<std::uint16_t>(Result);
}

/// @brief Decodes the binary16 bits `EncodeSurfaceCardHalf` produced (the test-side oracle).
[[nodiscard]] inline float DecodeSurfaceCardHalf(std::uint16_t Bits) noexcept
{
	const std::uint32_t Sign = (static_cast<std::uint32_t>(Bits) & 0x8000u) << 16u;
	const std::uint32_t Exponent = (static_cast<std::uint32_t>(Bits) >> 10u) & 0x1Fu;
	std::uint32_t       Mantissa = static_cast<std::uint32_t>(Bits) & 0x3FFu;
	std::uint32_t       Result   = 0u;
	if (Exponent == 0u)
	{
		if (Mantissa == 0u)
		{
			Result = Sign;
		}
		else
		{
			// Subnormal: normalize it into the binary32 exponent range.
			std::int32_t Shift = 0;
			while ((Mantissa & 0x400u) == 0u)
			{
				Mantissa <<= 1u;
				++Shift;
			}
			Mantissa &= 0x3FFu;
			const std::uint32_t Binary32Exponent =
				static_cast<std::uint32_t>(127 - 15 - Shift) << 23u;
			Result = Sign | Binary32Exponent | (Mantissa << 13u);
		}
	}
	else if (Exponent == 0x1Fu)
	{
		Result = Sign | 0x7F800000u | (Mantissa << 13u);
	}
	else
	{
		Result = Sign | ((Exponent + 127u - 15u) << 23u) | (Mantissa << 13u);
	}
	float Value = 0.0f;
	std::memcpy(&Value, &Result, sizeof(Value));
	return Value;
}

/// @brief The `R16_SFloat` value that means "no surface covers this texel" (`1.0`, the FAR end).
///
/// This is UE's `ClearValue = 1.0` convention (`LumenSurfaceCache.cpp:71`): the depth axis grows TOWARD
/// the viewer, so "nothing here" has to be the far end, not the near one. The pre-SC-08 encoding used
/// `0` (the near end), which is precisely why an empty texel used to pass the depth gate.
inline constexpr float KSurfaceCardEmptyDepth = 1.0f;

/// @brief How far below `1.0` a REAL depth is clamped, in binary16 steps (`1.0 - 2^-11`).
///
/// A covered texel therefore never stores the empty sentinel even when it sits exactly on the card's
/// outer face, so `Depth16 == 1.0` is an unambiguous "empty" test with no tolerance at all.
inline constexpr float KSurfaceCardMaxRealDepth = 0.99951171875f;

/// @brief What `BakeSkyCubeAndSH` needs (the analytic dome plus the two outputs it produces).
struct FSurfaceCacheSkyDesc
{
	FSkyDomeParams Params{};
	/// @brief Multiply the L2 ambient term by this (a caller-side ambient scale, `1` = physical).
	float AmbientScale = 1.0f;
};

/// @brief SC-08: one HARDWARE `SurfaceCacheCapture` request (the `Material` plugin's real pass).
///
/// The split between the two paths is deliberate and is the whole point of the entry point:
///
///   - **GPU path** (taken only when EVERY requirement holds): a `Material` instance is bound, the
///     material service is GPU-ready, it can hand back the `EMaterialPassType::SurfaceCacheCapture` PSO
///     for `EVertexFactoryType::LocalMesh`, the cache was initialized with the `SqrtAlbedo` encoding
///     (that pass emits `sqrt(albedo)` + `Opacity` + a 2-channel normal, i.e. exactly that encoding), and
///     the caller supplied the vertex / index buffers plus the frame-constant block the pass binds. The
///     capture is then RENDERED into the card's atlas tile through the caller's command list, so the
///     material's textures, alpha mask and emissive all land in the cache.
///   - **CPU path** (the fallback, and the ONLY path in a cook / CLI / headless process): the software
///     rasterizer in `MeshCardBuilder.h` runs with `Desc.BaseColor` / `Desc.Emissive`, which is what the
///     plugin has always done. Every fallback is counted (`Stats.MaterialPassFallbacks`) — never silent.
struct FSurfaceCacheMaterialPassCaptureDesc
{
	/// @brief The object whose card is captured (`KSurfaceCacheInvalidIndex` = a card set not registered).
	std::uint32_t ObjectId  = KSurfaceCacheInvalidIndex;
	std::uint32_t CardIndex = 0;
	/// @brief Overrides the object's bound material when `Generation != 0`.
	std::uint32_t MaterialInstanceIndex      = 0;
	std::uint32_t MaterialInstanceGeneration = 0;

	/// @brief The mesh, in the object's local space (the CPU fallback rasterizes it).
	std::span<const FVec3>         Positions;
	std::span<const FVec3>         Normals;
	std::span<const std::uint32_t> Indices;
	FMeshCardDesc                  Card{};
	/// @brief The CPU fallback's constant shading inputs (ignored by the GPU path).
	FVec3                          BaseColor{ 0.8f, 0.8f, 0.8f };
	FVec3                          Emissive{ 0.0f, 0.0f, 0.0f };
	float                          Opacity   = 1.0f;
	bool                           bTwoSided = false;

	// ── The GPU geometry + descriptor requirements (all of them, or the CPU fallback runs) ──────
	FRHIBufferHandle VertexBuffer{};
	FRHIBufferHandle IndexBuffer{};
	std::uint32_t    IndexCount = 0;
	/// @brief Set 0 binding 0 of the capture pass (the material frame constants).
	FRHIBufferHandle FrameConstantBuffer{};
	/// @brief The material frame-constant slot the caller's block belongs to.
	std::size_t      FrameSlot = 0;
};

static_assert(std::is_trivially_copyable_v<FSurfaceCacheMaterialPassCaptureDesc>,
	"the capture request is a plain value: spans + handles only, no owning pointer");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5c) W3-2 / SC-07 + SC-R11: the 8 x 8 CARD TILE list (the relight's dispatch unit)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Edge of one CARD TILE, in texels (`8`).
///
/// Ported from UE 5.6: `Engine/Shaders/Private/Lumen/LumenCardTile.ush:11` (`#define CARD_TILE_SIZE 8`).
/// A tile is the unit of BOTH the dispatch and the shadow mask: one workgroup owns `8 x 8` texels of one
/// card, so a light culled per tile saves its whole `64` texels.
inline constexpr std::uint32_t KSurfaceCacheCardTileSize = 8;

/// @brief Tiles per axis a card can have (`128 / 8 == 16`), i.e. the full range of the 4-bit field.
inline constexpr std::uint32_t KSurfaceCacheCardTileMaxCoord =
	KSurfaceCardMaxResolution / KSurfaceCacheCardTileSize;

/// @brief The packed tile that means "no tile here" (UE's `NULL_PACKED_CARD_TILE`).
inline constexpr std::uint32_t KSurfaceCacheNullCardTile = 0xFFFFFFFFu;

/// @brief Bits of the packed word that carry the card SLOT (`24`).
inline constexpr std::uint32_t KSurfaceCacheCardTileIndexBits = 24;
/// @brief Mask of the card slot inside the packed word (`0x00FFFFFF`).
inline constexpr std::uint32_t KSurfaceCacheCardTileIndexMask = (1u << KSurfaceCacheCardTileIndexBits) - 1u;
/// @brief Mask of one 4-bit tile coordinate (`0xF`).
inline constexpr std::uint32_t KSurfaceCacheCardTileCoordMask = 0xFu;

static_assert(KSurfaceCacheCardTileMaxCoord == 16u,
	"a 128-texel card is exactly 16 tiles per axis, which is the whole 4-bit field");
static_assert(KSurfaceCacheCardTileMaxCoord <= 0x10u,
	"a tile coordinate must fit the packed word's 4-bit field or the packer would silently alias tiles");
static_assert(KSurfaceCacheCardTileSize == 8u, "a tile is 8 x 8 texels (UE's CARD_TILE_SIZE)");

/// @brief The unpacked form of one packed card tile (UE's `FCardTileData`, `LumenCardTile.ush:14-18`).
struct FSurfaceCacheCardTileData
{
	std::uint32_t CardIndex  = 0; ///< the card's slot in the card SSBO
	std::uint32_t TileCoordX = 0; ///< tile column inside the card (`0 .. ceil(W/8)-1`)
	std::uint32_t TileCoordY = 0; ///< tile row inside the card (`0 .. ceil(H/8)-1`)
};

/// @brief Packs `(CardIndex, TileCoordX, TileCoordY)` into one word.
///
/// Ported from UE 5.6: `Engine/Shaders/Private/Lumen/LumenCardTile.ush:29-35` (`PackCardTileData`):
///
///   `Packed = (CardIndex & 0xFFFFFF) | ((TileX & 0xF) << 24) | ((TileY & 0xF) << 28)`
///
/// The bit layout is frozen: it is the SAME arithmetic the GLSL `SurfaceCachePackCardTile` performs, so a
/// CPU-built list and a GPU-built one are interchangeable byte for byte.
[[nodiscard]] constexpr std::uint32_t PackSurfaceCacheCardTile(std::uint32_t CardIndex,
	std::uint32_t TileCoordX, std::uint32_t TileCoordY) noexcept
{
	return (CardIndex & KSurfaceCacheCardTileIndexMask)
		| ((TileCoordX & KSurfaceCacheCardTileCoordMask) << 24u)
		| ((TileCoordY & KSurfaceCacheCardTileCoordMask) << 28u);
}

/// @brief Unpacks one word (`UnpackCardTileData`, `LumenCardTile.ush:20-27`).
[[nodiscard]] constexpr FSurfaceCacheCardTileData UnpackSurfaceCacheCardTile(std::uint32_t Packed) noexcept
{
	FSurfaceCacheCardTileData Tile;
	Tile.CardIndex  = Packed & KSurfaceCacheCardTileIndexMask;
	Tile.TileCoordX = (Packed >> 24u) & KSurfaceCacheCardTileCoordMask;
	Tile.TileCoordY = (Packed >> 28u) & KSurfaceCacheCardTileCoordMask;
	return Tile;
}

/// @brief `true` for a packed tile that addresses a real `(card, tile)` pair.
[[nodiscard]] constexpr bool IsSurfaceCacheCardTileValid(std::uint32_t Packed) noexcept
{
	if (Packed == KSurfaceCacheNullCardTile)
	{
		return false;
	}
	const FSurfaceCacheCardTileData Tile = UnpackSurfaceCacheCardTile(Packed);
	return Tile.TileCoordX < KSurfaceCacheCardTileMaxCoord
		&& Tile.TileCoordY < KSurfaceCacheCardTileMaxCoord;
}

/// @brief One dispatchable tile as the GPU reads it: 8 bytes, the packed tile + its object's card run.
///
/// The second word is what makes the REAL 1-bounce gather possible without a fifth SSBO slot: Maho stores
/// an object's cards CONTIGUOUSLY (`FSurfaceCacheMeshCardsGpu::Meta.z` / `.y` are the run's first slot and
/// length), so a tile that carries its own run can iterate every card of its own object directly in the
/// card SSBO -- no per-object record fetch, no indirection.
struct alignas(8) FSurfaceCacheCardTileGpu
{
	/// @brief `PackSurfaceCacheCardTile(CardIndex, TileCoordX, TileCoordY)`.
	std::uint32_t Packed = KSurfaceCacheNullCardTile;
	/// @brief `MakeSurfaceCacheCardLookup(FirstCardSlot, CardCount)` of the tile's OWN object.
	std::uint32_t ObjectCardRun = 0;

	[[nodiscard]] constexpr std::uint32_t GetCardIndex() const noexcept
	{
		return UnpackSurfaceCacheCardTile(Packed).CardIndex;
	}
	[[nodiscard]] constexpr std::uint32_t GetTileCoordX() const noexcept
	{
		return UnpackSurfaceCacheCardTile(Packed).TileCoordX;
	}
	[[nodiscard]] constexpr std::uint32_t GetTileCoordY() const noexcept
	{
		return UnpackSurfaceCacheCardTile(Packed).TileCoordY;
	}
	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return IsSurfaceCacheCardTileValid(Packed);
	}
};

static_assert(sizeof(FSurfaceCacheCardTileGpu) == 8,
	"a card tile is exactly two words: the packed tile + the object's card run");
static_assert(alignof(FSurfaceCacheCardTileGpu) == 8,
	"the tile stride must be 8 or a std430 array would disagree with sizeof");
static_assert(std::is_trivially_copyable_v<FSurfaceCacheCardTileGpu>,
	"the tile list crosses the DLL boundary and the SSBO upload as plain bytes");

/// @brief How many tiles a `EdgeX x EdgeY` card really needs (`ceil(W/8) * ceil(H/8)`).
///
/// THIS is the "no 64x empty dispatch" number. The pre-W3-2 kernel dispatched
/// `ceil(128/8) * ceil(128/8) == 256` workgroups for EVERY card, so a `16 x 16` card ran `256 * 64 ==
/// 16384` invocations for `256` real texels: a 64x waste. With this count a `16 x 16` card contributes
/// exactly `2 * 2 == 4` workgroups (`4 * 64 == 256` invocations), i.e. 100% occupancy.
[[nodiscard]] constexpr std::uint32_t CountSurfaceCacheCardTiles(std::uint32_t EdgeX,
	std::uint32_t EdgeY) noexcept
{
	const std::uint32_t CountX = (EdgeX + KSurfaceCacheCardTileSize - 1u) / KSurfaceCacheCardTileSize;
	const std::uint32_t CountY = (EdgeY + KSurfaceCacheCardTileSize - 1u) / KSurfaceCacheCardTileSize;
	return CountX * CountY;
}

/// @brief Fills the compact tile list of ONE card (row-major: `TileCoordY` outer, `TileCoordX` inner).
///
/// Deterministic by construction: the only inputs are the two edges and the run, and the loop order is
/// fixed, so two builds of the same card set produce byte-identical lists (the CI's `memcmp == 0` rule).
///
/// @param CardIndex     The card's slot in the card SSBO.
/// @param EdgeX,EdgeY   The card's REAL tile edges in texels (`FSurfaceCacheCardGpu::AtlasRect.z/.w`).
/// @param ObjectCardRun `MakeSurfaceCacheCardLookup(FirstSlot, Count)` of the card's own object.
/// @param OutTiles      Where the tiles land (`>= CountSurfaceCacheCardTiles(EdgeX, EdgeY)` slots).
/// @return How many tiles were written (`0` on a null span / a degenerate edge).
[[nodiscard]] inline std::uint32_t BuildSurfaceCacheCardTiles(std::uint32_t CardIndex,
	std::uint32_t EdgeX, std::uint32_t EdgeY, std::uint32_t ObjectCardRun,
	std::span<FSurfaceCacheCardTileGpu> OutTiles) noexcept
{
	if (EdgeX == 0u || EdgeY == 0u)
	{
		return 0u;
	}
	const std::uint32_t Need = CountSurfaceCacheCardTiles(EdgeX, EdgeY);
	if (OutTiles.size() < Need)
	{
		return 0u;
	}
	const std::uint32_t CountX = (EdgeX + KSurfaceCacheCardTileSize - 1u) / KSurfaceCacheCardTileSize;
	const std::uint32_t CountY = (EdgeY + KSurfaceCacheCardTileSize - 1u) / KSurfaceCacheCardTileSize;
	std::uint32_t Written = 0;
	for (std::uint32_t TileY = 0; TileY < CountY; ++TileY)
	{
		for (std::uint32_t TileX = 0; TileX < CountX; ++TileX)
		{
			FSurfaceCacheCardTileGpu& Tile = OutTiles[Written];
			Tile.Packed        = PackSurfaceCacheCardTile(CardIndex, TileX, TileY);
			Tile.ObjectCardRun = ObjectCardRun;
			++Written;
		}
	}
	return Written;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5d) W3-2 / SC-07: the STANDARD local-light GPU record (the Stage-3 Clustered Light Grid's contract)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief How many local lights one relight pass can carry at most (`63`; the sun is not in this array).
inline constexpr std::uint32_t KSurfaceCacheMaxLocalLights = 63u;

/// @brief What kind of light one `FSurfaceCacheLightGpu` record describes.
enum class ESurfaceCacheLightType : std::uint32_t
{
	Directional = 0, ///< an infinite light (the sun is still passed through `FSurfaceCacheLightingParams`)
	Point       = 1, ///< a radial light (`InvRadius` and `FalloffExponent` decide the attenuation)
	Spot        = 2, ///< a radial light with a cone (`Direction` + `CosOuter` + `InvCosInnerMinusOuter`)
};

/// @brief Flag bits of `FSurfaceCacheLightGpu::Meta[1]`.
enum class ESurfaceCacheLightFlags : std::uint32_t
{
	None          = 0,
	CastShadow    = 1u << 0, ///< this light gets a shadow-mask slot (the SDF / shadow map is traced)
	UseSdfOcclusion = 1u << 1, ///< the SDF clipmap may occlude this light (falls back to no shadow)
	InverseSquared = 1u << 2, ///< `FalloffExponent == 0` means "physical 1/d^2", mirrored as a bit
	AffectsIndirect = 1u << 3, ///< the light is folded into the 1-bounce gather (a "baked" light is not)
};

/// @brief One local light as the GPU sees it: 64 bytes, 16-byte aligned, std430-compatible.
///
/// Ported shape from UE 5.6 `Engine/Shaders/Private/Lumen/LumenSceneDirectLighting.ush:158-191`
/// (`FLumenPackedLight`: `WorldPositionHigh/Low + InvRadius`, `Color + FalloffExponent`,
/// `Direction`, `LightType`), compacted to four `vec4` rows so a Cluster Light Grid can emit it directly.
///
/// Layout (the GLSL `SurfaceCacheLocalLight` matches byte for byte):
///
///   row 0 `WorldPositionInvRadius` : xyz = world position, w = `1 / radius` (`0` = no radial falloff)
///   row 1 `ColorFalloff`           : rgb = HDR radiance (intensity folded in), w = `FalloffExponent`
///   row 2 `DirectionCosOuter`      : xyz = unit "light travels this way" direction, w = `cos(outer cone)`
///   row 3 `Meta`                   : x = `ESurfaceCacheLightType`, y = `ESurfaceCacheLightFlags`,
///                                    z = bit-cast `1 / (cos(inner) - cos(outer))` (the spot ramp),
///                                    w = the bit-cast `SourceRadius` in metres (`GetSourceRadius`)
struct alignas(16) FSurfaceCacheLightGpu
{
	/// xyz = world position, w = `1 / radius` (`0` = a directional / no-falloff light)
	float         WorldPositionInvRadius[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	/// rgb = HDR radiance, w = `FalloffExponent` (`0` = physical inverse-square)
	float         ColorFalloff[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	/// xyz = unit direction the light travels, w = `cos(outer cone)` (spot only)
	float         DirectionCosOuter[4] = { 0.0f, 0.0f, -1.0f, -1.0f };
	/// x = type, y = flags, z = spot ramp (bit-cast float), w = the bit-cast `SourceRadius` in metres
	std::uint32_t Meta[4] = { 0u, 0u, 0u, 0u };

	[[nodiscard]] constexpr std::uint32_t GetLightType() const noexcept { return Meta[0]; }
	[[nodiscard]] constexpr std::uint32_t GetFlags() const noexcept { return Meta[1]; }

	/// @brief The radius of the light's EMITTING shape in metres (`0` = a true point light).
	///
	/// UE 5.6 draws a `PointLight` / `SpotLight` as a small SPHERE (`ULightComponent::SourceRadius`,
	/// `Engine/Source/Runtime/Engine/Classes/Components/PointLightComponent.h:38-44`), and that radius does
	/// **not** enter the inverse-square denominator. The one distance falloff of a non-rect local light is
	/// `Engine/Shaders/Private/CapsuleLightIntegrate.ush:14-35` (`IntegrateLight`): `rcp(d^2 +
	/// Capsule.DistBiasSqr)` for a point light, i.e. **`1 / (d^2 + 1)`**, because `Capsule.DistBiasSqr = 1`
	/// (`Engine/Shaders/Private/DeferredLightingCommon.ush:320`; `:512`'s own comment: "technically just 1/d2
	/// but this avoids inf"). The radius's only role is the terminator wrap
	/// (`SphereHorizonCosWrap`, `CapsuleLight.ush:95-128`, called from `CapsuleLightIntegrate.ush:65-70`).
	///
	/// It is the AUTHOR's value, carried in `Meta[3]` -- the row's fourth word -- and never an engine-side
	/// luminaire size, so this record can be handed to `GPUDriven::FClusteredLightGpu` with no conversion and
	/// both gates (this gather and the forward shader) shade the level's own lamps.
	[[nodiscard]] constexpr float GetSourceRadius() const noexcept
	{
		return std::bit_cast<float>(Meta[3]);
	}

	/// @brief Stores the author's emitting radius (consumed by `SphereHorizonCosWrap`'s `SinAlphaSqr`).
	constexpr void SetSourceRadius(float RadiusMetres) noexcept
	{
		Meta[3] = std::bit_cast<std::uint32_t>(RadiusMetres);
	}
	[[nodiscard]] constexpr bool HasFlag(ESurfaceCacheLightFlags Flag) const noexcept
	{
		return (Meta[1] & static_cast<std::uint32_t>(Flag)) != 0u;
	}
	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return GetLightType() <= static_cast<std::uint32_t>(ESurfaceCacheLightType::Spot);
	}
};

static_assert(sizeof(FSurfaceCacheLightGpu) == 64,
	"a light record is four 16-byte rows: the std430 layout the GLSL struct declares");
static_assert(alignof(FSurfaceCacheLightGpu) == 16,
	"the record must be 16-byte aligned or a std430 array stride would disagree with sizeof");
static_assert(offsetof(FSurfaceCacheLightGpu, ColorFalloff) == 16, "ABI: row 1 is the colour / falloff");
static_assert(offsetof(FSurfaceCacheLightGpu, DirectionCosOuter) == 32, "ABI: row 2 is the cone");
static_assert(offsetof(FSurfaceCacheLightGpu, Meta) == 48, "ABI: row 3 is the meta word");
static_assert(std::is_trivially_copyable_v<FSurfaceCacheLightGpu>,
	"a light record crosses the DLL boundary and the SSBO upload as plain bytes");

/// @brief Builds one radial / directional light record (the only place the four rows are written).
///
/// @param Type              `Point` / `Spot` / `Directional`.
/// @param WorldPosition     The light's world position (ignored by a directional light).
/// @param Radiance          `colour * intensity` (HDR, already multiplied).
/// @param Radius            The influence radius (`<= 0` = infinite: no radial falloff).
/// @param FalloffExponent   UE's `FalloffExponent` (`0` = physical `1 / d^2`, `2` = a soft window).
/// @param Direction         The direction the light TRAVELS (unit; `{0,0,-1}` for a point light).
/// @param CosInner,CosOuter The spot cone cosines (`CosInner <= CosOuter` = a hard edge, still legal).
/// @param Flags             `ESurfaceCacheLightFlags` bits.
/// @param SourceRadius      The radius of the emitting SHAPE in metres (UE's `SourceRadius`; `0` = a point).
[[nodiscard]] inline FSurfaceCacheLightGpu MakeSurfaceCacheLightGpu(ESurfaceCacheLightType Type,
	const FVec3& WorldPosition, const FVec3& Radiance, float Radius, float FalloffExponent,
	const FVec3& Direction, float CosInner, float CosOuter, std::uint32_t Flags,
	float SourceRadius = 0.0f) noexcept
{
	FSurfaceCacheLightGpu Light;
	const FVec3 UnitDirection = Direction.Normalized();
	const FVec3 SafeDirection = (UnitDirection.LengthSq() > 0.0f) ? UnitDirection
																 : FVec3{ 0.0f, 0.0f, -1.0f };
	Light.WorldPositionInvRadius[0] = WorldPosition.X;
	Light.WorldPositionInvRadius[1] = WorldPosition.Y;
	Light.WorldPositionInvRadius[2] = WorldPosition.Z;
	Light.WorldPositionInvRadius[3] = (Radius > 0.0f) ? (1.0f / Radius) : 0.0f;

	Light.ColorFalloff[0] = (std::max)(0.0f, Radiance.X);
	Light.ColorFalloff[1] = (std::max)(0.0f, Radiance.Y);
	Light.ColorFalloff[2] = (std::max)(0.0f, Radiance.Z);
	Light.ColorFalloff[3] = (std::max)(0.0f, FalloffExponent);

	Light.DirectionCosOuter[0] = SafeDirection.X;
	Light.DirectionCosOuter[1] = SafeDirection.Y;
	Light.DirectionCosOuter[2] = SafeDirection.Z;
	Light.DirectionCosOuter[3] = (std::max)(-1.0f, (std::min)(CosOuter, 1.0f));

	std::uint32_t MetaFlags = Flags;
	if (FalloffExponent <= 0.0f)
	{
		MetaFlags |= static_cast<std::uint32_t>(ESurfaceCacheLightFlags::InverseSquared);
	}
	const float Inner = (std::max)(-1.0f, (std::min)(CosInner, 1.0f));
	const float Ramp  = 1.0f / (std::max)(Inner - Light.DirectionCosOuter[3], 1.0e-4f);

	Light.Meta[0] = static_cast<std::uint32_t>(Type);
	Light.Meta[1] = MetaFlags;
	Light.Meta[2] = std::bit_cast<std::uint32_t>(Ramp);
	Light.SetSourceRadius(SourceRadius);
	return Light;
}

/// @brief The `1 / (cos(inner) - cos(outer))` ramp a spot light carries in `Meta[2]`.
[[nodiscard]] inline float GetSurfaceCacheLightSpotRamp(const FSurfaceCacheLightGpu& Light) noexcept
{
	const float Ramp = std::bit_cast<float>(Light.Meta[2]);
	return (std::isfinite(Ramp) && Ramp > 0.0f) ? Ramp : 1.0e4f;
}

// ── The capsule light integral: `IntegrateLight` / `CreateCapsuleIntegrateContext`, as scalars ──────────
//
// UE's non-rect local light is a CAPSULE (`FCapsuleLight`, `Engine/Shaders/Private/DeferredLightingCommon.ush
// :314-324`): `Capsule.Length = SourceLength`, `Capsule.Radius = SourceRadius`, and
// `Capsule.LightPos[0/1] = ToLight -/+ 0.5 * Length * Tangent` (`:321-322`). Two formulas come out of it:
//
//   1. the distance falloff   -- `CapsuleLightIntegrate.ush:14-35`;
//   2. the cosine + terminator -- `:51-73`.
//
// The `1` of `1 / (d^2 + 1)` is `Capsule.DistBiasSqr` (`DeferredLightingCommon.ush:320`) -- a dimensional
// sentinel that keeps the falloff finite as `d -> 0`, exactly as `:512`'s comment says ("technically just
// 1/d2 but this avoids inf"). It is NOT the emitter radius: `+ SourceRadius^2` makes the delivered energy
// drift with the authored fixture size, which UE's model never does.

/// @brief `Capsule.DistBiasSqr` (`Engine/Shaders/Private/DeferredLightingCommon.ush:320`).
inline constexpr float KSurfaceCacheCapsuleDistBiasSqr = 1.0f;

/// @brief `SphereHorizonCosWrap` (`Engine/Shaders/Private/CapsuleLight.ush:95-128`), the `#if 1` branch.
///
/// @param SinAlphaSqr The squared sine of half the sphere's subtended angle; MUST be `> 0` (the caller gates
///                    on `SourceRadius > 0`, `CapsuleLightIntegrate.ush:65`), because the Hermite ramp at
///                    `:120` divides by `4 * SinAlpha`.
[[nodiscard]] inline float ComputeSurfaceCacheSphereHorizonCosWrap(float NoL, float SinAlphaSqr) noexcept
{
	const float SinAlpha = std::sqrt(SinAlphaSqr);
	if (NoL < SinAlpha)
	{
		// `NoL = max(NoL, -SinAlpha)` then `NoL = Pow2(SinAlpha + NoL) / (4 * SinAlpha)` (`:102`, `:120`).
		const float Clamped = (NoL > -SinAlpha) ? NoL : -SinAlpha;
		const float Sum     = SinAlpha + Clamped;
		NoL = (Sum * Sum) / (4.0f * SinAlpha);
	}
	return NoL;
}

/// @brief The TUBE arm: `LineIrradiance`'s `BaseIrradiance` (`Engine/Shaders/Private/CapsuleLight.ush:78-92`).
///
/// `Line0` / `Line1` point from the shaded point to the capsule's two ends (`DeferredLightingCommon.ush
/// :321-322`). Multiplied out this is `1 / (|L0||L1|(1 + cos)/2 + DistanceBiasSqr)`; with `L0 == L1` it is
/// exactly the point branch of `IntegrateLight` (`CapsuleLightIntegrate.ush:28`). The denominator is
/// `>= DistanceBiasSqr > 0`, so no epsilon is needed.
[[nodiscard]] inline float ComputeSurfaceCacheLineIrradianceFalloff(const FVec3& Line0, const FVec3& Line1,
	float DistanceBiasSqr) noexcept
{
	const float InvLength0  = 1.0f / std::sqrt(Line0.LengthSq());
	const float InvLength1  = 1.0f / std::sqrt(Line1.LengthSq());
	const float InvLength01 = InvLength0 * InvLength1;
	const float CosSubtended = Line0.Dot(Line1) * InvLength01;
	return InvLength01 / ((CosSubtended * 0.5f) + 0.5f + (DistanceBiasSqr * InvLength01));
}

/// @brief `Capsule.Length` — UE's `FLightShaderParameters::SourceLength` (`DeferredLightingCommon.ush:317`).
///
/// This record has no such word and the manifest authors no tube, so every lamp is `Length == 0`, which is
/// UE's own definition of a POINT light (`SourceLength` exists only as an optional tube on
/// `PointLightComponent.h:44/58`). Named rather than inlined so the reason is greppable and so the tube arm
/// below is the one place a length-carrying record would enter.
inline constexpr float KSurfaceCacheCapsuleLength = 0.0f;

/// @brief `IntegrateLight`'s `Falloff` (`Engine/Shaders/Private/CapsuleLightIntegrate.ush:14-35`).
///
/// The two arms are UE's own branch: `Capsule.Length > 0` goes through `LineIrradiance` (`:19-24`), otherwise
/// `rcp(DistSqr + DistBiasSqr)` (`:27-29`).
[[nodiscard]] inline float ComputeSurfaceCacheCapsuleFalloff(const FVec3& ToLight, float CapsuleLength,
	const FVec3& CapsuleTangent) noexcept
{
	if (CapsuleLength > 0.0f)
	{
		// `Capsule.LightPos[0/1] = ToLight -/+ 0.5 * Length * Tangent` (`DeferredLightingCommon.ush:321-322`).
		const FVec3 HalfAxis = CapsuleTangent * (0.5f * CapsuleLength);
		return ComputeSurfaceCacheLineIrradianceFalloff(ToLight - HalfAxis, ToLight + HalfAxis,
			KSurfaceCacheCapsuleDistBiasSqr);
	}
	return 1.0f / (ToLight.LengthSq() + KSurfaceCacheCapsuleDistBiasSqr);
}

/// @brief The radial / cone attenuation of one local light (`FDeferredLightData`'s falloff, ported).
///
/// Ported from UE 5.6 `Engine/Shaders/Private/DeferredLightingCommon.ush`
/// (`GetLocalLightAttenuation`: `pow(saturate(1 - d^2 * InvRadius^2), FalloffExponent)` or the capsule
/// integral) plus the spot ramp `saturate((dot(-ToLight, Dir) - cosOuter) * InvCosInnerMinusOuter)`.
///
/// The inverse-square denominator is `d^2 + Capsule.DistBiasSqr` = **`1 / (d^2 + 1)`**
/// (`CapsuleLightIntegrate.ush:28`, `DistBiasSqr = 1` at `DeferredLightingCommon.ush:320`). The emitter
/// radius `SourceRadius` is NOT in it: it is read from the record (`GetSourceRadius`, `Meta[3]`) and feeds
/// only `SinAlphaSqr = saturate(Radius^2 * Falloff)` + `SphereHorizonCosWrap` (`:65-70`), i.e. the
/// terminator. That is the one thing UE does with it, and it is what makes a lamp's energy independent of
/// the fixture size the level authored.
///
/// @param OutToLight The unit vector from the surface TOWARDS the light (also valid for a directional one).
/// @param WorldNormal The shading normal (unit); needed because the cosine is NOT `dot(N, ToLight)` once the
///                    emitter has a radius -- see `OutNoL`.
/// @param OutNoL     `saturate(NoL)` after the sphere terminator (`CapsuleLightIntegrate.ush:72`); the
///                   caller must use THIS cosine instead of its own `dot(N, ToLight)`, exactly as UE passes
///                   `Context.NoL` beside `Context.L` (`:122`). A directional light has no emitting shape, so
///                   its `OutNoL` is the plain `saturate(dot(N, -Direction))`.
/// @return The attenuation in `[0, 1]` (`1` for a directional light, which has no falloff).
[[nodiscard]] inline float ComputeSurfaceCacheLocalLightAttenuation(const FSurfaceCacheLightGpu& Light,
	const FVec3& WorldPosition, const FVec3& WorldNormal, FVec3& OutToLight, float& OutNoL) noexcept
{
	const FVec3 Position{ Light.WorldPositionInvRadius[0], Light.WorldPositionInvRadius[1],
		Light.WorldPositionInvRadius[2] };
	const FVec3 Direction{ Light.DirectionCosOuter[0], Light.DirectionCosOuter[1],
		Light.DirectionCosOuter[2] };
	const float InvRadius = Light.WorldPositionInvRadius[3];
	const float Exponent  = Light.ColorFalloff[3];
	OutNoL = 1.0f;

	if (Light.GetLightType() == static_cast<std::uint32_t>(ESurfaceCacheLightType::Directional))
	{
		// A directional light TRAVELS along `Direction`, so the surface sees `-Direction`. It has no emitting
		// shape, so its cosine is the plain geometric one (`CapsuleLightIntegrate.ush:62`'s `dot(N, L)`, never
		// the `Capsule.Radius > 0` wrap at `:65`).
		OutToLight = FVec3{ -Direction.X, -Direction.Y, -Direction.Z };
		OutNoL = (std::min)(1.0f, (std::max)(0.0f, WorldNormal.Dot(OutToLight)));
		return 1.0f;
	}

	const FVec3 Delta{ Position.X - WorldPosition.X, Position.Y - WorldPosition.Y,
		Position.Z - WorldPosition.Z };
	const float DistanceSq = Delta.LengthSq();
	const float Distance   = std::sqrt(DistanceSq);
	OutToLight = (Distance > 1.0e-6f) ? Delta / Distance : FVec3{ 0.0f, 1.0f, 0.0f };

	// `IntegrateLight` (`CapsuleLightIntegrate.ush:14-35`): `rcp(d^2 + DistBiasSqr)` for a `Length == 0`
	// capsule, i.e. `1 / (d^2 + 1)`; `ComputeSurfaceCacheLineIrradianceFalloff` above is the tube arm.
	const float CapsuleFalloff = ComputeSurfaceCacheCapsuleFalloff(Delta, KSurfaceCacheCapsuleLength,
		Direction);
	float Falloff = 1.0f;
	if (InvRadius > 0.0f)
	{
		const float Normalized = DistanceSq * InvRadius * InvRadius;
		Falloff = (Exponent > 0.0f) ? std::pow((std::max)(0.0f, 1.0f - Normalized), Exponent)
									: CapsuleFalloff;
	}
	else if (Exponent <= 0.0f)
	{
		// No radius and no exponent: a bare inverse-square light (a point light without a proxy radius).
		Falloff = CapsuleFalloff;
	}

	// `CreateCapsuleIntegrateContext`'s cosine half (`CapsuleLightIntegrate.ush:58-72`): the geometric cosine
	// first, then -- only when the record authored a radius -- the sphere terminator, then `saturate`.
	float NoL = WorldNormal.Dot(OutToLight);
	const float SourceRadius = Light.GetSourceRadius();
	if (SourceRadius > 0.0f)
	{
		const float SinAlphaSqr = (std::min)(1.0f, (std::max)(0.0f, SourceRadius * SourceRadius * Falloff));
		NoL = ComputeSurfaceCacheSphereHorizonCosWrap(NoL, SinAlphaSqr);
	}
	OutNoL = (std::min)(1.0f, (std::max)(0.0f, NoL));

	if (Light.GetLightType() == static_cast<std::uint32_t>(ESurfaceCacheLightType::Spot))
	{
		const float CosOuter = Light.DirectionCosOuter[3];
		const float Spot     = (std::max)(0.0f, (std::min)(
			(-OutToLight.Dot(Direction) - CosOuter) * GetSurfaceCacheLightSpotRamp(Light), 1.0f));
		Falloff *= Spot;
	}
	return (std::max)(0.0f, Falloff);
}

/// @brief The exact diffuse response of ONE local light (the CPU oracle of the GLSL kernel body).
///
/// `Radiance * Attenuation * NoL`, where `NoL` is the CAPSULE integral's cosine -- `saturate(dot(N, ToLight))`
/// with the sphere terminator applied when the record authored a `SourceRadius > 0`
/// (`CapsuleLightIntegrate.ush:65-72`). It is what a regression compares `SurfaceCache.Relight` against for
/// every light type, so it must not re-derive `dot(N, ToLight)` here: UE passes `Context.NoL` beside
/// `Context.L` for exactly that reason (`:122`).
[[nodiscard]] inline FVec3 EvaluateSurfaceCacheLocalLight(const FSurfaceCacheLightGpu& Light,
	const FVec3& WorldPosition, const FVec3& WorldNormal, float& OutAttenuation) noexcept
{
	const FVec3 Normal = WorldNormal.Normalized();
	FVec3 ToLight{ 0.0f, 1.0f, 0.0f };
	float NoL = 0.0f;
	OutAttenuation = ComputeSurfaceCacheLocalLightAttenuation(Light, WorldPosition, Normal, ToLight, NoL);
	const float Scale = OutAttenuation * NoL;
	return FVec3{ Light.ColorFalloff[0] * Scale, Light.ColorFalloff[1] * Scale,
		Light.ColorFalloff[2] * Scale };
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5e) W3-2 / SC-07 + SC-R12: the per-tile SHADOW MASK (7-bit factor + 1-bit complete, atomic accumulate)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Bits one tile texel spends in the shadow mask (`8`: 7 factor bits + 1 complete bit).
inline constexpr std::uint32_t KSurfaceCacheShadowMaskRayBits = 8;
/// @brief Bits of the quantized shadow factor (`7`: `127` levels, UE's non-coloured `SHADOW_FACTOR_BITS`).
inline constexpr std::uint32_t KSurfaceCacheShadowFactorBits = 7;
/// @brief Mask of the factor (`0x7F`).
inline constexpr std::uint32_t KSurfaceCacheShadowFactorMask = (1u << KSurfaceCacheShadowFactorBits) - 1u;
/// @brief The "this texel's shadow factor is final" bit (`0x80`).
inline constexpr std::uint32_t KSurfaceCacheShadowCompleteMask = 1u << KSurfaceCacheShadowFactorBits;
/// @brief Texels one tile covers (`8 * 8 == 64`).
inline constexpr std::uint32_t KSurfaceCacheShadowMaskTexelCount =
	KSurfaceCacheCardTileSize * KSurfaceCacheCardTileSize;
/// @brief 32-bit words one (tile, light) mask occupies (`8 * 64 / 32 == 16`).
inline constexpr std::uint32_t KSurfaceCacheShadowMaskDwordsPerTile =
	(KSurfaceCacheShadowMaskRayBits * KSurfaceCacheShadowMaskTexelCount) / 32u;

static_assert(KSurfaceCacheShadowMaskDwordsPerTile == 16u,
	"8 bits x 64 texels is 512 bits == 16 dwords: the stride the GLSL atomic index is built from");
static_assert(KSurfaceCacheShadowFactorBits + 1u == KSurfaceCacheShadowMaskRayBits,
	"the factor and the complete bit must fill EXACTLY one 8-bit texel slot, no more, no less");

/// @brief The texel index a `(CoordX, CoordY)` inside a tile addresses (`x + y * 8`).
[[nodiscard]] constexpr std::uint32_t ComputeSurfaceCacheShadowTexelIndex(std::uint32_t CoordX,
	std::uint32_t CoordY) noexcept
{
	return (CoordY & (KSurfaceCacheCardTileSize - 1u)) * KSurfaceCacheCardTileSize
		+ (CoordX & (KSurfaceCacheCardTileSize - 1u));
}

/// @brief The dword inside one (tile, light) mask that holds `TexelIndex` (4 texels per dword).
[[nodiscard]] constexpr std::uint32_t GetSurfaceCacheShadowWordInTile(std::uint32_t TexelIndex) noexcept
{
	return TexelIndex >> 2u;
}

/// @brief The bit position of `TexelIndex` inside its dword (`0 / 8 / 16 / 24`).
[[nodiscard]] constexpr std::uint32_t GetSurfaceCacheShadowBitShift(std::uint32_t TexelIndex) noexcept
{
	return (TexelIndex & 3u) * KSurfaceCacheShadowMaskRayBits;
}

/// @brief The absolute dword index of one (tile, light, word) inside the whole mask buffer.
///
/// Ported from UE 5.6 `Engine/Shaders/Private/Lumen/LumenSceneDirectLighting.ush:101-155`
/// (`SHADOW_MASK_CARD_TILE_DWORDS * CardTileIndex + BitOffset / 32`), extended with the LIGHT slot
/// because Maho keeps one mask per (tile, light) in a single flat buffer instead of per-light tile lists.
[[nodiscard]] constexpr std::uint32_t GetSurfaceCacheShadowWordIndex(std::uint32_t TileIndex,
	std::uint32_t LightSlot, std::uint32_t WordInTile, std::uint32_t LightsPerTile) noexcept
{
	const std::uint32_t Stride = (LightsPerTile == 0u) ? 1u : LightsPerTile;
	return (TileIndex * Stride + LightSlot) * KSurfaceCacheShadowMaskDwordsPerTile + WordInTile;
}

/// @brief How many dwords a mask buffer for `TileCount` tiles at `LightsPerTile` needs.
[[nodiscard]] constexpr std::uint64_t GetSurfaceCacheShadowMaskBytes(std::uint32_t TileCount,
	std::uint32_t LightsPerTile) noexcept
{
	const std::uint64_t Stride = (LightsPerTile == 0u) ? 1u : LightsPerTile;
	return static_cast<std::uint64_t>(TileCount) * Stride * KSurfaceCacheShadowMaskDwordsPerTile
		* sizeof(std::uint32_t);
}

/// @brief The 7-bit quantization of a shadow factor (`uint(Factor * 127)`), plus the complete bit.
[[nodiscard]] constexpr std::uint32_t EncodeSurfaceCacheShadowMask(float Factor, bool bComplete) noexcept
{
	const float    Clamped = (Factor > 0.0f) ? ((Factor < 1.0f) ? Factor : 1.0f) : 0.0f;
	const std::uint32_t Quantized = static_cast<std::uint32_t>(Clamped
		* static_cast<float>(KSurfaceCacheShadowFactorMask) + 0.5f);
	return (Quantized & KSurfaceCacheShadowFactorMask)
		| (bComplete ? KSurfaceCacheShadowCompleteMask : 0u);
}

/// @brief Decodes one 8-bit texel slot back into its factor / complete pair.
[[nodiscard]] constexpr float DecodeSurfaceCacheShadowFactor(std::uint32_t Mask) noexcept
{
	return static_cast<float>(Mask & KSurfaceCacheShadowFactorMask)
		/ static_cast<float>(KSurfaceCacheShadowFactorMask);
}

/// @brief `true` when the 8-bit slot carries the "final" bit.
[[nodiscard]] constexpr bool IsSurfaceCacheShadowComplete(std::uint32_t Mask) noexcept
{
	return (Mask & KSurfaceCacheShadowCompleteMask) != 0u;
}

/// @brief Accumulates one texel's shadow factor into the mask (the CPU twin of the atomic Or/And pair).
///
/// Ported from UE 5.6: `LumenSceneDirectLighting.ush:131-155` (`WriteShadowMaskRay`): the `complete` flag
/// means "clear the slot first, then OR the final value", otherwise the value ACCUMULATES with an OR —
/// which is exactly how several rays of the same light compose without a read-modify-write race when the
/// GPU side uses `InterlockedAnd` / `InterlockedOr` on the same dword.
///
/// @param Words      The whole mask buffer (dword addressed).
/// @param TileIndex  The tile's index in the frame's tile list.
/// @param LightSlot  The light slot inside that tile (`0` = the sun).
/// @param CoordX/Y   The texel inside the tile (`0 .. 7`).
/// @param Factor     The shadow factor (`1` = fully lit).
/// @param bComplete  `true` = this value is final (the slot is cleared first).
/// @param LightsPerTile The buffer's per-tile light stride (`Config.LightsPerTile`).
/// @return `false` when the write falls outside `Words` (never a silent out-of-bounds).
[[nodiscard]] inline bool WriteSurfaceCacheShadowMask(std::span<std::uint32_t> Words,
	std::uint32_t TileIndex, std::uint32_t LightSlot, std::uint32_t CoordX, std::uint32_t CoordY,
	float Factor, bool bComplete, std::uint32_t LightsPerTile) noexcept
{
	if (LightSlot >= LightsPerTile)
	{
		return false;
	}
	const std::uint32_t TexelIndex = ComputeSurfaceCacheShadowTexelIndex(CoordX, CoordY);
	const std::uint32_t WordIndex  = GetSurfaceCacheShadowWordIndex(TileIndex, LightSlot,
		GetSurfaceCacheShadowWordInTile(TexelIndex), LightsPerTile);
	if (WordIndex >= Words.size())
	{
		return false;
	}
	const std::uint32_t Shift = GetSurfaceCacheShadowBitShift(TexelIndex);
	// The slot a `complete` write CLEARS is the whole 8-bit texel (7-bit factor + the 1-bit `complete`
	// flag). Masking with the factor alone left the previous `complete` bit in place, so the very first
	// "final" write of a slot never set it -- the relight then read the mask as incomplete and fell back to
	// "unshadowed", which is a silent shadow leak (the W3-2 acceptance gate caught it as a codec round-trip
	// failure).
	const std::uint32_t Slot  = (KSurfaceCacheShadowFactorMask | KSurfaceCacheShadowCompleteMask) << Shift;
	const std::uint32_t Bits  = EncodeSurfaceCacheShadowMask(Factor, bComplete) << Shift;
	if (bComplete)
	{
		Words[WordIndex] = (Words[WordIndex] & ~Slot) | (Bits & Slot);
	}
	else
	{
		Words[WordIndex] |= Bits;
	}
	return true;
}

/// @brief Reads one texel's shadow factor back (`OutComplete` reports the "final" bit).
[[nodiscard]] inline bool ReadSurfaceCacheShadowMask(std::span<const std::uint32_t> Words,
	std::uint32_t TileIndex, std::uint32_t LightSlot, std::uint32_t CoordX, std::uint32_t CoordY,
	std::uint32_t LightsPerTile, float& OutFactor, bool& bOutComplete) noexcept
{
	OutFactor    = 1.0f;
	bOutComplete = false;
	if (LightSlot >= LightsPerTile)
	{
		return false;
	}
	const std::uint32_t TexelIndex = ComputeSurfaceCacheShadowTexelIndex(CoordX, CoordY);
	const std::uint32_t WordIndex  = GetSurfaceCacheShadowWordIndex(TileIndex, LightSlot,
		GetSurfaceCacheShadowWordInTile(TexelIndex), LightsPerTile);
	if (WordIndex >= Words.size())
	{
		return false;
	}
	const std::uint32_t Mask = (Words[WordIndex] >> GetSurfaceCacheShadowBitShift(TexelIndex))
		& (KSurfaceCacheShadowFactorMask | KSurfaceCacheShadowCompleteMask);
	OutFactor    = DecodeSurfaceCacheShadowFactor(Mask);
	bOutComplete = IsSurfaceCacheShadowComplete(Mask);
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5f) W3-2 / SC-13 + SC-R09: the GPU feedback record and the 16-bucket refresh scheduler
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Bit fields of a feedback record's first word: the card slot in the low 24 bits.
inline constexpr std::uint32_t KSurfaceCacheFeedbackCardBits = 24;
/// @brief Mask of the card slot (`0xFFFFFF`).
inline constexpr std::uint32_t KSurfaceCacheFeedbackCardMask = (1u << KSurfaceCacheFeedbackCardBits) - 1u;
/// @brief Bits of the requested ResLevel in the first word (`8`).
inline constexpr std::uint32_t KSurfaceCacheFeedbackResLevelBits = 8;
/// @brief Mask of the ResLevel once shifted down (`0xFF`).
inline constexpr std::uint32_t KSurfaceCacheFeedbackResLevelMask = (1u << KSurfaceCacheFeedbackResLevelBits) - 1u;
/// @brief A page coordinate spends 8 bits per axis (a card page is at most 128 texels / 16 per tile).
inline constexpr std::uint32_t KSurfaceCacheFeedbackPageCoordBits = 8;
/// @brief Mask of one page coordinate (`0xFF`).
inline constexpr std::uint32_t KSurfaceCacheFeedbackPageCoordMask =
	(1u << KSurfaceCacheFeedbackPageCoordBits) - 1u;
/// @brief Hit counts saturate at `0xFFFF` (UE's `min(PrevCount + Count, 0xffff)`).
inline constexpr std::uint32_t KSurfaceCacheFeedbackMaxHits = 0xFFFFu;

/// @brief One GPU feedback record: TWO packed words, 8 bytes (the consumer pass emits them).
///
/// Ported from UE 5.6 `Engine/Source/Runtime/Renderer/Private/Lumen/LumenSurfaceCacheFeedback.cpp:301-380`
/// (`UpdateSurfaceCacheFeedback`):
///
///   `PackedA = CardIndex (b0..23) | DesiredResLevel (b24..31)`
///   `PackedB = PageX (b0..7) | PageY (b8..15) | HitCount (b16..31)`
///
/// The layout is the REQUEST identity, so the GPU-side dedupe (`StreamingCore`'s Murmur-based open
/// addressing, whose CPU twin is `Maho::StreamingFeedbackHashKey`) hashes exactly `(PackedA, PackedB)`
/// and two shaders that see the same page emit the same two words.
struct alignas(8) FSurfaceCacheFeedbackEntryGpu
{
	std::uint32_t PackedA = 0;
	std::uint32_t PackedB = 0;

	[[nodiscard]] constexpr std::uint32_t GetCardIndex() const noexcept
	{
		return PackedA & KSurfaceCacheFeedbackCardMask;
	}
	[[nodiscard]] constexpr std::uint32_t GetDesiredResLevel() const noexcept
	{
		return (PackedA >> KSurfaceCacheFeedbackCardBits) & KSurfaceCacheFeedbackResLevelMask;
	}
	[[nodiscard]] constexpr std::uint32_t GetPageX() const noexcept
	{
		return PackedB & KSurfaceCacheFeedbackPageCoordMask;
	}
	[[nodiscard]] constexpr std::uint32_t GetPageY() const noexcept
	{
		return (PackedB >> KSurfaceCacheFeedbackPageCoordBits) & KSurfaceCacheFeedbackPageCoordMask;
	}
	[[nodiscard]] constexpr std::uint32_t GetHitCount() const noexcept
	{
		return (PackedB >> (2u * KSurfaceCacheFeedbackPageCoordBits)) & KSurfaceCacheFeedbackMaxHits;
	}
	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return GetHitCount() != 0u && GetDesiredResLevel() <= KSurfaceCacheMaxResLevel;
	}
};

static_assert(sizeof(FSurfaceCacheFeedbackEntryGpu) == 8,
	"a feedback record is exactly two words: the request identity the hash is built from");
static_assert(alignof(FSurfaceCacheFeedbackEntryGpu) == 8, "the feedback stride must be 8");
static_assert(std::is_trivially_copyable_v<FSurfaceCacheFeedbackEntryGpu>,
	"a feedback record crosses the DLL boundary as plain bytes");

/// @brief Packs one feedback record (the ONLY place the two words are written).
[[nodiscard]] constexpr FSurfaceCacheFeedbackEntryGpu MakeSurfaceCacheFeedbackEntryGpu(
	std::uint32_t CardIndex, std::uint32_t DesiredResLevel, std::uint32_t PageX, std::uint32_t PageY,
	std::uint32_t HitCount) noexcept
{
	FSurfaceCacheFeedbackEntryGpu Entry;
	Entry.PackedA = (CardIndex & KSurfaceCacheFeedbackCardMask)
		| ((DesiredResLevel & KSurfaceCacheFeedbackResLevelMask) << KSurfaceCacheFeedbackCardBits);
	Entry.PackedB = (PageX & KSurfaceCacheFeedbackPageCoordMask)
		| ((PageY & KSurfaceCacheFeedbackPageCoordMask) << KSurfaceCacheFeedbackPageCoordBits)
		| (((std::min)(HitCount, KSurfaceCacheFeedbackMaxHits))
			<< (2u * KSurfaceCacheFeedbackPageCoordBits));
	return Entry;
}

/// @brief One card the refresh scheduler wants re-lit, with the distance bucket that decided it.
struct FSurfaceCacheRefreshRequest
{
	std::uint32_t CardIndex       = KSurfaceCacheInvalidIndex;
	std::uint32_t DesiredResLevel = KSurfaceCardMinResLevel;
	std::uint32_t PageX           = 0;
	std::uint32_t PageY           = 0;
	std::uint32_t HitCount        = 0;
	/// @brief `ComputeCardDistanceBucket(Distance)` (`0` = nearest, `15` = far field).
	std::uint32_t DistanceBucket  = KSurfaceCacheDistanceBucketCount;
	float         Distance        = 0.0f;
	/// @brief The tie-break inside a bucket: lower wins (`ComputeCardRefreshPriority`).
	float         Priority        = 0.0f;
};

static_assert(std::is_trivially_copyable_v<FSurfaceCacheRefreshRequest>,
	"a refresh request is copied into the plan by value");

/// @brief SC-R09: the priority that decides which card wins a budget slot, ported from UE 5.6.
///
/// Ported from UE 5.6 `Engine/Source/Runtime/Renderer/Private/Lumen/LumenSurfaceCacheFeedback.cpp:326-380`:
///
///   `Priority = Distance + 2500 + 2500 * (1 - HitCount / FeedbackBufferSize)`
///
/// The `2500` base is the same constant the SC-02 reallocation penalty uses, so "a card the screen does not
/// hit" ranks strictly worse than "a card that was just requested"; the second term makes a page with FEW
/// hits (i.e. a growing requirement the screen has only started to touch) the most urgent of all.
[[nodiscard]] inline float ComputeCardRefreshPriority(float Distance, std::uint32_t HitCount,
	std::uint32_t FeedbackBufferSize) noexcept
{
	const float SafeDistance = (std::isfinite(Distance) ? (std::max)(0.0f, Distance) : 0.0f);
	const float Capacity     = static_cast<float>((FeedbackBufferSize == 0u) ? 1u : FeedbackBufferSize);
	const float Hits         = static_cast<float>((std::min)(HitCount, static_cast<std::uint32_t>(Capacity)));
	const float Ratio        = (std::max)(0.0f, (std::min)(Hits / Capacity, 1.0f));
	return SafeDistance + 2500.0f + 2500.0f * (1.0f - Ratio);
}

/// @brief The 16 exponential distance buckets' occupancy of one budget decision (UE's `RequestHistogram`).
struct FSurfaceCacheDistanceBucketHistogram
{
	std::uint32_t Count[KSurfaceCacheDistanceBucketCount] = {};
	std::uint32_t Total = 0;

	void Reset() noexcept
	{
		for (std::uint32_t& Bucket : Count)
		{
			Bucket = 0u;
		}
		Total = 0u;
	}

	/// @brief Adds one request to its bucket (`Bucket >= 16` is clamped into the far bucket).
	void Add(std::uint32_t Bucket) noexcept
	{
		const std::uint32_t Index = (std::min)(Bucket, KSurfaceCacheDistanceBucketCount - 1u);
		++Count[Index];
		++Total;
	}

	/// @brief The LAST bucket a probe of `Budget` can afford (`16` = not even one request fits).
	///
	/// This is the load-bearing half of `LumenSceneRendering.cpp:1546-1601`: walk the buckets from NEAR to
	/// FAR, accumulate, and stop at the first one the budget cannot fully cover. Everything nearer than the
	/// returned bucket is guaranteed a slot; the returned bucket itself is granted PARTIALLY (`Remainder`).
	[[nodiscard]] std::uint32_t FindLastBucket(std::uint32_t Budget) const noexcept
	{
		if (Budget == 0u)
		{
			return KSurfaceCacheDistanceBucketCount;
		}
		std::uint32_t Accumulated = 0;
		for (std::uint32_t Bucket = 0; Bucket < KSurfaceCacheDistanceBucketCount; ++Bucket)
		{
			const std::uint32_t Next = Accumulated + Count[Bucket];
			if (Next > Budget)
			{
				return Bucket;
			}
			Accumulated = Next;
		}
		return KSurfaceCacheDistanceBucketCount - 1u;
	}

	/// @brief How many requests the buckets below `LastBucket` already spend.
	[[nodiscard]] std::uint32_t CountBefore(std::uint32_t LastBucket) const noexcept
	{
		std::uint32_t Accumulated = 0;
		const std::uint32_t Limit = (std::min)(LastBucket, KSurfaceCacheDistanceBucketCount);
		for (std::uint32_t Bucket = 0; Bucket < Limit; ++Bucket)
		{
			Accumulated += Count[Bucket];
		}
		return Accumulated;
	}
};

/// @brief W3-2 / SC-13: truncates a refresh list by the 16 exponential distance buckets.
///
/// Ported from UE 5.6 `Engine/Source/Runtime/Renderer/Private/Lumen/LumenSceneRendering.cpp:1546-1601`
/// (`LastBucketRequestCount`): the budget is spent NEAREST FIRST, and a request whose bucket is beyond the
/// last affordable one is dropped no matter how important it claims to be.
///
/// The output order is deterministic and is the order the caller must dispatch in:
///   1. every request with `DistanceBucket < LastBucket`, in ascending (bucket, priority, card) order;
///   2. then the affordable `Remainder` of `LastBucket`, best priority first, card index as the tie-break.
///
/// @param Requests         The candidate requests (any order; the function imposes its own).
/// @param Budget           How many slots exist.
/// @param OutAccepted      Receives the accepted indices (`>= Budget` slots required).
/// @param OutLastBucket    The last bucket the budget reached (`16` = nothing fit).
/// @return How many indices were written (`0` when nothing fits).
[[nodiscard]] inline std::uint32_t SelectSurfaceCacheRefreshRequestsByDistanceBucket(
	std::span<const FSurfaceCacheRefreshRequest> Requests, std::uint32_t Budget,
	std::span<std::uint32_t> OutAccepted, std::uint32_t& OutLastBucket) noexcept
{
	OutLastBucket = KSurfaceCacheDistanceBucketCount;
	if (Requests.empty() || Budget == 0u || OutAccepted.empty())
	{
		return 0u;
	}
	const std::uint32_t Capacity = (std::min)(Budget, static_cast<std::uint32_t>(OutAccepted.size()));

	FSurfaceCacheDistanceBucketHistogram Histogram;
	for (const FSurfaceCacheRefreshRequest& Request : Requests)
	{
		Histogram.Add(Request.DistanceBucket);
	}
	const std::uint32_t LastBucket = Histogram.FindLastBucket(Capacity);
	OutLastBucket = LastBucket;
	if (LastBucket >= KSurfaceCacheDistanceBucketCount)
	{
		return 0u;
	}

	std::uint32_t Accepted = 0;

	// Pass 1: every bucket strictly nearer than `LastBucket` is guaranteed a slot. The deterministic
	// order is (bucket asc, priority asc, card asc), which is a stable total order for a fixed input.
	const std::uint32_t SourceCount = static_cast<std::uint32_t>(Requests.size());
	for (std::uint32_t Bucket = 0; Bucket < LastBucket && Accepted < Capacity; ++Bucket)
	{
		while (Accepted < Capacity)
		{
			std::uint32_t Best = KSurfaceCacheInvalidIndex;
			for (std::uint32_t Index = 0; Index < SourceCount; ++Index)
			{
				const FSurfaceCacheRefreshRequest& Candidate = Requests[Index];
				if ((std::min)(Candidate.DistanceBucket, KSurfaceCacheDistanceBucketCount - 1u) != Bucket)
				{
					continue;
				}
				bool bAlready = false;
				for (std::uint32_t Slot = 0; Slot < Accepted; ++Slot)
				{
					if (OutAccepted[Slot] == Index)
					{
						bAlready = true;
						break;
					}
				}
				if (bAlready)
				{
					continue;
				}
				if (Best == KSurfaceCacheInvalidIndex)
				{
					Best = Index;
					continue;
				}
				const FSurfaceCacheRefreshRequest& Current = Requests[Best];
				if (Candidate.Priority < Current.Priority
					|| (Candidate.Priority == Current.Priority
						&& Candidate.CardIndex < Current.CardIndex))
				{
					Best = Index;
				}
			}
			if (Best == KSurfaceCacheInvalidIndex)
			{
				break;
			}
			OutAccepted[Accepted++] = Best;
		}
	}

	// Pass 2: the LAST bucket is granted PARTIALLY, best priority first (UE's `LastBucketRequestCount`).
	// Everything beyond it is refused, which is the structural guarantee the acceptance criterion names:
	// a far card can never take a slot a near card wanted.
	const std::uint32_t UsedBefore = Histogram.CountBefore(LastBucket);
	std::uint32_t       Remainder  = (Capacity > UsedBefore) ? (Capacity - UsedBefore) : 0u;
	while (Remainder > 0u && Accepted < Capacity)
	{
		std::uint32_t Best = KSurfaceCacheInvalidIndex;
		for (std::uint32_t Index = 0; Index < SourceCount; ++Index)
		{
			const FSurfaceCacheRefreshRequest& Candidate = Requests[Index];
			if ((std::min)(Candidate.DistanceBucket, KSurfaceCacheDistanceBucketCount - 1u) != LastBucket)
			{
				continue;
			}
			bool bAlready = false;
			for (std::uint32_t Slot = 0; Slot < Accepted; ++Slot)
			{
				if (OutAccepted[Slot] == Index)
				{
					bAlready = true;
					break;
				}
			}
			if (bAlready)
			{
				continue;
			}
			if (Best == KSurfaceCacheInvalidIndex)
			{
				Best = Index;
				continue;
			}
			const FSurfaceCacheRefreshRequest& Current = Requests[Best];
			if (Candidate.Priority < Current.Priority
				|| (Candidate.Priority == Current.Priority && Candidate.CardIndex < Current.CardIndex))
			{
				Best = Index;
			}
		}
		if (Best == KSurfaceCacheInvalidIndex)
		{
			break;
		}
		OutAccepted[Accepted++] = Best;
		--Remainder;
	}
	return Accepted;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5g) W3-2 / SC-13 + SC-R15/R16: the OPTIONAL octahedral RadianceCache interpolation layer
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The world-space shape of one octahedral probe grid (a single clipmap level, UE-compatible).
///
/// Ported shape from UE 5.6 `Engine/Source/Runtime/Renderer/Private/Lumen/LumenRadianceCache.cpp`
/// (the clipmap's `ProbeResolution` / `CellSize` / `ProbeTMin`) and
/// `Engine/Shaders/Private/Lumen/LumenRadianceCacheInterpolation.ush:154-212` (`GetRadianceProbeClipmap`).
struct FRadianceCacheProbeGridDesc
{
	std::uint32_t ProbesX = 4; ///< probes along X
	std::uint32_t ProbesY = 2; ///< probes along Y
	std::uint32_t ProbesZ = 4; ///< probes along Z
	/// @brief World position of probe `(0, 0, 0)` (the clipmap's translated origin).
	FVec3         Origin{ 0.0f, 0.0f, 0.0f };
	/// @brief World distance between two neighbouring probes.
	float         CellSize = 200.0f;
	/// @brief Usable octahedral texels per probe (`KProbeOctahedralSize` by default).
	std::uint32_t ProbeResolution = KProbeOctahedralSize;
	/// @brief `ReprojectionRadius = ProbeTMin * ReprojectionRadiusScale` (the parallax sphere).
	float         ProbeTMin = 10.0f;
	float         ReprojectionRadiusScale = 1.0f;
	/// @brief The coarsest prefiltered level the cone rule may select.
	std::uint32_t MaxMip = 3u;
	/// @brief Multiplies the interpolated radiance (`0` behaves as `1`).
	float         RadianceScale = 1.0f;

	[[nodiscard]] std::uint32_t GetProbeCount() const noexcept
	{
		return (std::max)(1u, ProbesX) * (std::max)(1u, ProbesY) * (std::max)(1u, ProbesZ);
	}

	/// @brief How many `FVec3` radiance texels the whole grid holds.
	[[nodiscard]] std::size_t GetTexelCount() const noexcept
	{
		const std::size_t Res = static_cast<std::size_t>((std::max)(1u, ProbeResolution));
		return static_cast<std::size_t>(GetProbeCount()) * Res * Res;
	}

	/// @brief The world position of probe `(X, Y, Z)`.
	[[nodiscard]] FVec3 GetProbePosition(std::uint32_t X, std::uint32_t Y, std::uint32_t Z) const noexcept
	{
		const float Cell = (CellSize > 0.0f) ? CellSize : 1.0f;
		return FVec3{ Origin.X + static_cast<float>(X) * Cell,
			Origin.Y + static_cast<float>(Y) * Cell, Origin.Z + static_cast<float>(Z) * Cell };
	}

	/// @brief `true` when the grid addresses at least one texel per probe.
	[[nodiscard]] bool IsValid() const noexcept
	{
		return ProbesX != 0u && ProbesY != 0u && ProbesZ != 0u && ProbeResolution != 0u
			&& CellSize > 0.0f;
	}
};

static_assert(std::is_trivially_copyable_v<FRadianceCacheProbeGridDesc>,
	"the probe grid crosses the DLL boundary as a plain value");

/// @brief Which probe grid / which corner a sample resolved to (`FRadianceCacheCoverage`, UE-adapted).
struct FRadianceCacheCoverage
{
	bool          bValid        = false;
	std::uint32_t ClipmapIndex  = 0;
	FVec3         CornerPosition{ 0.0f, 0.0f, 0.0f };
};

/// @brief One interpolated radiance-cache tap (`FRadianceCacheSample`).
struct FRadianceCacheSample
{
	FVec3 Radiance{ 0.0f, 0.0f, 0.0f };
	/// @brief How far the ray that produced the tap travelled (`ProbeTMin` when the tap was sky).
	float TraceHitDistance = 0.0f;
	/// @brief How much of the tap is SKY (`1` = the trace escaped, `0` = a fully local tap).
	float SkyVisibility = 0.0f;
	/// @brief The prefiltered mip the cone rule selected (observable: it must rise with the cone).
	std::uint32_t MipLevel = 0u;
};

static_assert(std::is_trivially_copyable_v<FRadianceCacheSample>,
	"a radiance-cache tap is returned by value");

/// @brief `RayIntersectSphere`, ported 1:1 from UE 5.6 `Common.ush:2009-2036`.
///
/// `RayDirection` need not be unit length; the roots are returned through `OutNear` / `OutFar`, and
/// `false` means "no intersection" (UE returns `-1` for both in that case).
[[nodiscard]] inline bool SurfaceCacheRayIntersectSphere(const FVec3& RayOrigin, const FVec3& RayDirection,
	const FVec3& SphereCenter, float SphereRadius, float& OutNear, float& OutFar) noexcept
{
	OutNear = -1.0f;
	OutFar  = -1.0f;
	const FVec3 Local{ RayOrigin.X - SphereCenter.X, RayOrigin.Y - SphereCenter.Y,
		RayOrigin.Z - SphereCenter.Z };
	const float  QuadA = RayDirection.Dot(RayDirection);
	const float  QuadB = 2.0f * RayDirection.Dot(Local);
	const float  QuadC = Local.LengthSq() - SphereRadius * SphereRadius;
	const float  Discriminant = QuadB * QuadB - 4.0f * QuadA * QuadC;
	if (Discriminant < 0.0f || std::fabs(QuadA) < 1.0e-12f)
	{
		return false;
	}
	const float Root = std::sqrt(Discriminant);
	OutNear = (-QuadB - Root) / (2.0f * QuadA);
	OutFar  = (-QuadB + Root) / (2.0f * QuadA);
	return true;
}

/// @brief SC-R15: the prefiltered mip a cone of `ConeHalfAngle` needs, ported from UE 5.6.
///
/// Ported from UE 5.6 `LumenRadianceCacheInterpolation.ush:383-390`:
///
///   `NumTexels = sqrt(1 - cos(ConeHalfAngle)) * ProbeResolution`
///   `MipLevel  = clamp(log2(NumTexels), 0, MaxMip)`
[[nodiscard]] inline std::uint32_t ComputeRadianceCacheConeMip(float ConeHalfAngleCosine,
	std::uint32_t ProbeResolution, std::uint32_t MaxMip) noexcept
{
	const float Cosine = (std::max)(-1.0f, (std::min)(std::isfinite(ConeHalfAngleCosine)
			? ConeHalfAngleCosine : 1.0f, 1.0f));
	const float NumTexels = std::sqrt((std::max)(0.0f, 1.0f - Cosine))
		* static_cast<float>((ProbeResolution == 0u) ? 1u : ProbeResolution);
	float Mip = (NumTexels > 1.0e-6f) ? std::log2(NumTexels) : 0.0f;
	if (!std::isfinite(Mip))
	{
		Mip = 0.0f;
	}
	const float Ceiling = static_cast<float>((std::min)(MaxMip, 8u));
	const float Clamped = (std::max)(0.0f, (std::min)(Mip, Ceiling));
	return static_cast<std::uint32_t>(Clamped + 0.5f);
}

/// @brief SC-R15: the stochastic trilinear corner selector, ported from UE 5.6.
///
/// Ported from UE 5.6 `Engine/Shaders/Private/StochasticLighting/StochasticLightingUpsample.ush:51-87`
/// (`GetStochasticTrilinearOffset`): the eight trilinear weights are laid out as a cumulative distribution
/// and ONE corner is picked by the random scalar. One tap instead of eight, with the same expectation.
///
/// @param RandomScalar        `[0, 1)` (a hash of the pixel / probe, never a frame-varying RNG).
/// @param InterpolationWeights The eight weights, in the order `000,100,010,110,001,101,011,111`.
/// @param OutOffset            The chosen corner (`0`/`1` per axis).
[[nodiscard]] inline bool GetRadianceCacheStochasticOffset(float RandomScalar,
	const float (&InterpolationWeights)[8], std::uint32_t (&OutOffset)[3]) noexcept
{
	OutOffset[0] = 0u;
	OutOffset[1] = 0u;
	OutOffset[2] = 0u;
	if (!std::isfinite(RandomScalar))
	{
		return false;
	}
	const float Target = (std::max)(0.0f, (std::min)(RandomScalar, 0.99999994f));
	float       Accumulated = 0.0f;
	for (std::uint32_t Corner = 0; Corner < 8u; ++Corner)
	{
		Accumulated += (std::max)(0.0f, InterpolationWeights[Corner]);
		if (Target < Accumulated)
		{
			OutOffset[0] = Corner & 1u;
			OutOffset[1] = (Corner >> 1u) & 1u;
			OutOffset[2] = (Corner >> 2u) & 1u;
			return true;
		}
	}
	// The weights did not sum to 1 (a degenerate input): fall back to the nearest corner, never to NaN.
	OutOffset[0] = 1u;
	OutOffset[1] = 1u;
	OutOffset[2] = 1u;
	return false;
}

/// @brief The eight trilinear weights of a fractional probe coordinate.
[[nodiscard]] inline void ComputeRadianceCacheInterpolationWeights(const FVec3& Alphas,
	float (&OutWeights)[8]) noexcept
{
	const float X = Alphas.X;
	const float Y = Alphas.Y;
	const float Z = Alphas.Z;
	const float OneX = 1.0f - X;
	const float OneY = 1.0f - Y;
	const float OneZ = 1.0f - Z;
	OutWeights[0] = OneX * OneY * OneZ;
	OutWeights[1] = X * OneY * OneZ;
	OutWeights[2] = OneX * Y * OneZ;
	OutWeights[3] = X * Y * OneZ;
	OutWeights[4] = OneX * OneY * Z;
	OutWeights[5] = X * OneY * Z;
	OutWeights[6] = OneX * Y * Z;
	OutWeights[7] = X * Y * Z;
}

/// @brief The fractional probe coordinate of a world position (`GetRadianceProbeCoordFloat`).
[[nodiscard]] inline FVec3 ComputeRadianceCacheProbeCoordFloat(const FVec3& WorldPosition,
	const FRadianceCacheProbeGridDesc& Grid) noexcept
{
	const float Cell = (Grid.CellSize > 0.0f) ? Grid.CellSize : 1.0f;
	return FVec3{ (WorldPosition.X - Grid.Origin.X) / Cell, (WorldPosition.Y - Grid.Origin.Y) / Cell,
		(WorldPosition.Z - Grid.Origin.Z) / Cell };
}

/// @brief Samples ONE probe's octahedral radiance at a cone mip (`SampleRadianceCacheProbe`).
///
/// The "mip" is realised as a box filter of `2^Mip x 2^Mip` usable texels: storing a real mip chain for a
/// `8 x 8` octahedral map would cost more than it saves, and the cone rule only needs `0..3`. The box is
/// centred on the tapped texel and every tap is FOLDED back onto the usable square (`OctFoldTexel`), so a
/// cone that straddles the map's seam interpolates the neighbouring face instead of clamping it.
///
/// @param Atlas   `Grid.GetTexelCount()` radiance texels (`ProbeResolution^2` per probe, X fastest).
/// @param Grid    The grid the atlas belongs to.
/// @param Probe   The probe's linear index (`(Z * ProbesY + Y) * ProbesX + X`).
/// @param Direction The world direction to look up (unit).
/// @param Mip     The prefilter width (`0` = one texel).
[[nodiscard]] inline FVec3 SampleRadianceCacheProbe(std::span<const FVec3> Atlas,
	const FRadianceCacheProbeGridDesc& Grid, std::uint32_t Probe, const FVec3& Direction,
	std::uint32_t Mip) noexcept
{
	const std::uint32_t Res = (std::max)(1u, Grid.ProbeResolution);
	const std::size_t   Base = static_cast<std::size_t>(Probe) * Res * Res;
	if (Atlas.empty() || Base + static_cast<std::size_t>(Res) * Res > Atlas.size())
	{
		return FVec3{ 0.0f, 0.0f, 0.0f };
	}
	const FVec2 Texel = OctDirectionToTexel(Direction, Res);
	const std::int32_t CenterX = static_cast<std::int32_t>(std::floor(Texel.X));
	const std::int32_t CenterY = static_cast<std::int32_t>(std::floor(Texel.Y));
	const std::uint32_t Span = 1u << (std::min)(Mip, 8u);
	const std::int32_t  Half = static_cast<std::int32_t>(Span / 2u);

	FVec3 Accumulator{ 0.0f, 0.0f, 0.0f };
	std::uint32_t Taps = 0u;
	for (std::uint32_t OffsetY = 0; OffsetY < Span; ++OffsetY)
	{
		for (std::uint32_t OffsetX = 0; OffsetX < Span; ++OffsetX)
		{
			const std::int32_t X = CenterX - Half + static_cast<std::int32_t>(OffsetX);
			const std::int32_t Y = CenterY - Half + static_cast<std::int32_t>(OffsetY);
			const FOctTexel Folded = OctFoldTexel(X, Y, Res);
			const FVec3& Value = Atlas[Base + static_cast<std::size_t>(Folded.Y) * Res + Folded.X];
			Accumulator.X += Value.X;
			Accumulator.Y += Value.Y;
			Accumulator.Z += Value.Z;
			++Taps;
		}
	}
	if (Taps == 0u)
	{
		return FVec3{ 0.0f, 0.0f, 0.0f };
	}
	const float Inverse = 1.0f / static_cast<float>(Taps);
	return FVec3{ Accumulator.X * Inverse, Accumulator.Y * Inverse, Accumulator.Z * Inverse };
}

/// @brief SC-R15: one probe tap WITH the spherical parallax correction, ported from UE 5.6.
///
/// Ported from UE 5.6 `LumenRadianceCacheInterpolation.ush:277-347`
/// (`SampleRadianceCacheProbeWithParallaxCorrection`, `SIMPLE_SPHERE_PARALLAX` branch):
///
///   `ReprojectionRadius = ReprojectionRadiusScale * ProbeTMin`
///   `T                  = RayIntersectSphere(WorldPos, Dir, (ProbePos, ReprojectionRadius)).y`
///   `ReprojectedDir     = WorldPos + Dir * T - ProbePos`
///   `CorrectionFactor   = T^2 / (ReprojectionRadius * dot(ReprojectedDir, Dir))`
///   `Radiance          *= CorrectionFactor`
///
/// Why it matters: without it a probe that sits INSIDE geometry keeps radiating the light of the surface
/// it is embedded in toward every direction, which is the classic grid-shaped leak. Moving the tap to where
/// the ray actually leaves the probe's sphere removes that bias, and the `CorrectionFactor` re-normalizes
/// the energy the longer path would otherwise dim.
[[nodiscard]] inline FRadianceCacheSample SampleRadianceCacheProbeWithParallaxCorrection(
	std::span<const FVec3> Atlas, const FRadianceCacheProbeGridDesc& Grid, const FVec3& ProbePosition,
	const FVec3& WorldPosition, const FVec3& WorldDirection, std::uint32_t ProbeIndex,
	std::uint32_t MipLevel, bool& bOutMiss) noexcept
{
	bOutMiss = false;
	const float TMin = (Grid.ProbeTMin > 0.0f) ? Grid.ProbeTMin : 1.0f;
	const float ReprojectionRadius = TMin * ((Grid.ReprojectionRadiusScale > 0.0f)
			? Grid.ReprojectionRadiusScale : 1.0f);

	float Near = 0.0f;
	float Far  = 0.0f;
	FVec3 ReprojectedDirection = WorldDirection;
	float CorrectionFactor = 1.0f;

	if (SurfaceCacheRayIntersectSphere(WorldPosition, WorldDirection, ProbePosition,
			ReprojectionRadius, Near, Far) && std::isfinite(Far))
	{
		const FVec3 Intersection{ WorldPosition.X + WorldDirection.X * Far,
			WorldPosition.Y + WorldDirection.Y * Far, WorldPosition.Z + WorldDirection.Z * Far };
		const FVec3 Direction{ Intersection.X - ProbePosition.X, Intersection.Y - ProbePosition.Y,
			Intersection.Z - ProbePosition.Z };
		const float Cosine = Direction.Dot(WorldDirection);
		ReprojectedDirection = Direction;
		const float Denominator = ReprojectionRadius * Cosine;
		CorrectionFactor = (std::fabs(Denominator) > 1.0e-6f)
			? (Far * Far) / Denominator
			: 1.0f;
		if (!std::isfinite(CorrectionFactor) || CorrectionFactor <= 0.0f)
		{
			CorrectionFactor = 1.0f;
			bOutMiss = true;
		}
	}
	else
	{
		// The sphere is behind the point: fall back to the un-reprojected direction (UE's own degrade).
		bOutMiss = true;
	}

	const FVec3 Radiance = SampleRadianceCacheProbe(Atlas, Grid, ProbeIndex, ReprojectedDirection, MipLevel);

	FRadianceCacheSample Sample;
	const float Scale = (Grid.RadianceScale > 0.0f) ? Grid.RadianceScale : 1.0f;
	Sample.Radiance = FVec3{ Radiance.X * CorrectionFactor * Scale,
		Radiance.Y * CorrectionFactor * Scale, Radiance.Z * CorrectionFactor * Scale };
	Sample.TraceHitDistance = ReprojectionRadius;
	Sample.SkyVisibility = 0.0f;
	Sample.MipLevel = MipLevel;
	return Sample;
}

/// @brief SC-R15/R16: the full interpolated radiance-cache tap, ported from UE 5.6.
///
/// Ported from UE 5.6 `LumenRadianceCacheInterpolation.ush:372-440` (`SampleRadianceCacheInterpolated`):
/// the stochastic 2x2x2 trilinear walk around `floor(CoordFloat - 0.5)` with the corner chosen by
/// `GetRadianceCacheStochasticOffset` and each corner parallax-corrected on its own probe sphere.
///
/// Outside the grid the sample is INVALID (`bOutValid == false`) and the radiance is `0`, which is the
/// "no coverage" answer a consumer must treat as `TraceHitDistance = infinity` (never as black light).
[[nodiscard]] inline FRadianceCacheSample SampleRadianceCacheInterpolated(std::span<const FVec3> Atlas,
	const FRadianceCacheProbeGridDesc& Grid, const FVec3& WorldPosition, const FVec3& WorldDirection,
	float ConeHalfAngleCosine, float RandomScalar, bool& bOutValid) noexcept
{
	bOutValid = false;
	FRadianceCacheSample Result;
	if (!Grid.IsValid() || Atlas.size() < Grid.GetTexelCount())
	{
		return Result;
	}
	const FVec3 CoordFloat = ComputeRadianceCacheProbeCoordFloat(WorldPosition, Grid);
	const FVec3 CornerFloat{ CoordFloat.X - 0.5f, CoordFloat.Y - 0.5f, CoordFloat.Z - 0.5f };
	const FVec3 Alphas{ CornerFloat.X - std::floor(CornerFloat.X),
		CornerFloat.Y - std::floor(CornerFloat.Y), CornerFloat.Z - std::floor(CornerFloat.Z) };

	float Weights[8];
	ComputeRadianceCacheInterpolationWeights(Alphas, Weights);

	std::uint32_t Offset[3] = { 0u, 0u, 0u };
	(void)GetRadianceCacheStochasticOffset(RandomScalar, Weights, Offset);

	const std::int32_t CornerX = static_cast<std::int32_t>(std::floor(CornerFloat.X)) + static_cast<std::int32_t>(Offset[0]);
	const std::int32_t CornerY = static_cast<std::int32_t>(std::floor(CornerFloat.Y)) + static_cast<std::int32_t>(Offset[1]);
	const std::int32_t CornerZ = static_cast<std::int32_t>(std::floor(CornerFloat.Z)) + static_cast<std::int32_t>(Offset[2]);

	// Edge fade (SC-R16): a corner probe outside the grid makes the whole tap invalid instead of clamping
	// onto the boundary probe -- a clamped tap is a light leak that grows with the distance to the grid.
	if (CornerX < 0 || CornerY < 0 || CornerZ < 0
		|| CornerX >= static_cast<std::int32_t>(Grid.ProbesX)
		|| CornerY >= static_cast<std::int32_t>(Grid.ProbesY)
		|| CornerZ >= static_cast<std::int32_t>(Grid.ProbesZ))
	{
		return Result;
	}

	const std::uint32_t ProbeIndex = static_cast<std::uint32_t>(CornerZ)
			* (Grid.ProbesY * Grid.ProbesX)
		+ static_cast<std::uint32_t>(CornerY) * Grid.ProbesX + static_cast<std::uint32_t>(CornerX);
	const FVec3 ProbePosition = Grid.GetProbePosition(static_cast<std::uint32_t>(CornerX),
		static_cast<std::uint32_t>(CornerY), static_cast<std::uint32_t>(CornerZ));
	const std::uint32_t Mip = ComputeRadianceCacheConeMip(ConeHalfAngleCosine,
		Grid.ProbeResolution, Grid.MaxMip);

	bool bMiss = false;
	const FVec3 UnitDirection = WorldDirection.Normalized();
	Result = SampleRadianceCacheProbeWithParallaxCorrection(Atlas, Grid, ProbePosition, WorldPosition,
		(UnitDirection.LengthSq() > 0.0f) ? UnitDirection : FVec3{ 0.0f, 0.0f, 1.0f }, ProbeIndex, Mip,
		bMiss);
	bOutValid = !bMiss;
	return Result;
}

/// @brief The one-line probe-index rule the module uses to fill / read the atlas (`(Z*Y + Y)*X + X`).
[[nodiscard]] inline std::uint32_t ComputeRadianceCacheProbeIndex(const FRadianceCacheProbeGridDesc& Grid,
	std::uint32_t X, std::uint32_t Y, std::uint32_t Z) noexcept
{
	return (Z * Grid.ProbesY + Y) * Grid.ProbesX + X;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5h) WAVE 2B / W2B.1: Lumen Screen Probe Gather (SPG) + roughness-adaptive hybrid reflections
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// UE 5.6 read-only references this section ports (every constant is traced to a line):
//   LumenScreenProbeGather.cpp:68-96    `DownsampleFactor := 16` / `TracingOctahedronResolution := 8`
//   LumenScreenProbeGather.cpp:217-234  `Temporal.MaxFramesAccumulated := 10` / `NormalThreshold := 45`
//   LumenScreenProbeGather.cpp:562-605  the radiance-cache clipmap + the per-frame probe budget
//   LumenScreenProbeGather.usf:1051-1160 `ScreenProbeIntegrateCS` (the depth-weight jitter rejection
//                                        `exp2(-1000000 * rel^2)` and the plane-distance metric)
//   LumenReflections.cpp:64-95,107-179  `RadianceCache.MinRoughness .2` / `MaxRoughness .35` /
//                                        `RoughnessFadeLength .1` / `GGXSamplingBias .1`
//   LumenReflections.cpp:912-1090       the temporal + spatial denoiser parameter blocks
//   LumenSoftwareRayTracing.ush:828-895 the trace ladder (cards -> heightfields -> voxels) and
//                                        `CalculateVoxelTraceStartDistance`
//   OctahedralCommon.ush:18-34          `UnitVectorToOctahedron` / `OctahedronToUnitVector`
//   LumenReflectionDenoiserCommon.ush:35-51 `GetSpecularDominantDirFactor` / `GetSpecularLobeHalfAngle`
//   LumenReflectionDenoiserSpatial.usf:80-135 the bilateral depth / normal / luminance kernel
//
// Why this is SPLIT into "16 px probe grid + 8x8 octahedral atlas" and not a full-resolution effect:
//   - a probe is placed on every 16 x 16 pixel tile (`KScreenProbeDownsampleFactor`), so a 1920 x 1080
//     view needs `120 x 68 == 8160` probes and every probe trace is amortized over 256 pixels;
//   - the probe's radiance is an `8 x 8` octahedral map (`KScreenProbeOctahedronResolution`), i.e. one
//     trace per texel, which is `64` traces per probe and `0.25` traces per pixel;
//   - the octahedral square is the UE `OctahedralCommon.ush` codec verbatim (`OctahedronEncode` /
//     `OctahedronDecode` below), so a texel's direction is the SAME direction a `sampler2D` tap of the
//     same texel would produce -- that identity is what the acceptance suite grades to `1e-4`.
//
// The trace LADDER is the whole point of the mechanism (UE `ConeTraceLumenScene`): a cheap screen-space
// march finds the near field, a MeshCard / SurfaceCache radiance query covers what the screen does not
// show, and the L2 sky SH closes the remainder. Every rung is an independent oracle, so a black result
// can only be produced by the rung that was supposed to answer.

/// @brief UE's screen-probe tile: one probe per 16 x 16 pixels (`DownsampleFactor`).
inline constexpr std::uint32_t KScreenProbeDownsampleFactor = 16;

/// @brief Usable octahedral edge of one probe's radiance map (`TracingOctahedronResolution == 8`).
inline constexpr std::uint32_t KScreenProbeOctahedronResolution = 8;

/// @brief Directions (== texels) one probe stores (`8 * 8`).
inline constexpr std::uint32_t KScreenProbeTexelCount =
	KScreenProbeOctahedronResolution * KScreenProbeOctahedronResolution;

/// @brief The temporal accumulation ceiling (`Temporal.MaxFramesAccumulated == 10`).
inline constexpr std::uint32_t KScreenProbeMaxFramesAccumulated = 10;

/// @brief The history normal rejection cone in degrees (`Temporal.NormalThreshold == 45`).
inline constexpr float KScreenProbeHistoryNormalThresholdDegrees = 45.0f;

/// @brief UE's reflection probe-classification tile edge (`8 x 8` pixels classify one tile).
inline constexpr std::uint32_t KReflectionTileSize = 8;

/// @brief The reflection temporal denoiser's frame ceiling (the W2B.1 contract is 4 frames).
inline constexpr std::uint32_t KReflectionMaxFramesAccumulated = 4;

/// @brief The five rungs a screen probe can be answered from (the ladder, in evaluation order).
///
/// `Miss` is only ever returned when every rung declined; the module reports it as a counted event, so a
/// black probe is observable rather than silent.
enum class EScreenProbeHitType : std::uint32_t
{
	Miss   = 0, ///< no rung answered (the probe keeps the sky DC term, never NaN / black-by-accident)
	Screen = 1, ///< the screen-space march hit a depth-buffer surface
	Card   = 2, ///< the MeshCard / SurfaceCache radiance query answered
	Sky    = 3, ///< the L2 sky SH closed the ray
};

/// @brief The reflection trace's own ladder (screen hit / probe fallback / sky).
enum class EReflectionHitType : std::uint32_t
{
	Miss      = 0, ///< the SSR march ran out of steps or left the screen
	Screen    = 1, ///< a screen-space hit (the SSR colour)
	Card      = 2, ///< a SurfaceCache card / probe-radiance hit (the smooth fallback)
	Sky       = 3, ///< the L2 sky SH (the rough-surface fallback)
};

/// @brief The 8 x 8 tile classification (UE's `ScreenProbeTileClassification` for reflections).
enum class EReflectionTileType : std::uint32_t
{
	Smooth = 0, ///< every texel is under `MaxRoughnessToTrace`: trace the tile
	Mixed  = 1, ///< the tile straddles the threshold: trace per pixel, fade the rest
	Rough  = 2, ///< every texel is past the fade: skip the trace, use the probe / SH fallback
};

/// @brief `UnitVectorToOctahedron`, ported 1:1 from UE 5.6 `OctahedralCommon.ush:18-26`.
///
/// The name is the PLAN's (`OctahedronEncode`); the body is `OctEncodeDirection`'s, which the octahedral
/// probe codec in section 3 has carried since Wave 0. Keeping ONE body is what makes the screen probe's
/// octahedral map and the radiance-cache probe's octahedral map address the same direction for the same
/// texel -- a second, "cleaned up" copy is how the two drift apart.
[[nodiscard]] inline FVec2 OctahedronEncode(const FVec3& Direction) noexcept
{
	return OctEncodeDirection(Direction);
}

/// @brief `OctahedronToUnitVector`, ported 1:1 from UE 5.6 `OctahedralCommon.ush:28-34`.
[[nodiscard]] inline FVec3 OctahedronDecode(const FVec2& Oct) noexcept
{
	return OctDecodeDirection(Oct);
}

/// @brief The continuous texel coordinate of a direction in a `Resolution x Resolution` octahedral map.
[[nodiscard]] inline FVec2 OctahedronDirectionToTexel(const FVec3& Direction,
	std::uint32_t Resolution) noexcept
{
	return OctDirectionToTexel(Direction, Resolution);
}

/// @brief The direction of the CENTRE of texel `(X, Y)` of a `Resolution x Resolution` octahedral map.
[[nodiscard]] inline FVec3 OctahedronTexelToDirection(std::uint32_t X, std::uint32_t Y,
	std::uint32_t Resolution) noexcept
{
	return OctTexelToDirection(X, Y, Resolution);
}

/// @brief The linear index of texel `(X, Y)` inside one probe (`Y * Resolution + X`, X fastest).
[[nodiscard]] inline std::uint32_t OctahedronTexelIndex(std::uint32_t X, std::uint32_t Y,
	std::uint32_t Resolution) noexcept
{
	const std::uint32_t Edge = (std::max)(1u, Resolution);
	return ((Y < Edge) ? Y : Edge - 1u) * Edge + ((X < Edge) ? X : Edge - 1u);
}

/// @brief Every tuning knob of the screen-probe gather (the SERVICE's default is UE's).
struct FScreenProbeGatherConfig
{
	std::uint32_t DownsampleFactor      = KScreenProbeDownsampleFactor;   ///< pixels per probe edge
	std::uint32_t OctahedronResolution  = KScreenProbeOctahedronResolution; ///< texels per probe edge
	std::uint32_t MaxFramesAccumulated  = KScreenProbeMaxFramesAccumulated;
	/// @brief Screen-space march steps (the first rung's cost knob).
	std::uint32_t ScreenTraceSteps      = 24;
	/// @brief Spatial bilateral filter radius, in PROBE cells (`1` = the 3x3 neighbourhood).
	std::uint32_t SpatialFilterKernelRadius = 1;
	/// @brief The history rejection cone (`KScreenProbeHistoryNormalThresholdDegrees`).
	float         NormalThresholdDegrees = KScreenProbeHistoryNormalThresholdDegrees;
	/// @brief The history rejection depth band, RELATIVE to the probe's own view depth.
	float         RelativeDepthThreshold = 0.02f;
	/// @brief How far one probe ray reaches (world units).
	float         ProbeMaxTraceDistance  = 200.0f;
	/// @brief The screen march's `t` growth factor (a geometric stride: near steps stay small).
	float         ScreenTraceStrideScale = 1.35f;
	/// @brief A depth-buffer surface counts as a hit when the ray is this many steps in front of it.
	float         ScreenTraceThicknessScale = 2.0f;
	/// @brief The bilateral DEPTH weight's exponent (`exp2(-Scale * rel^2)`, UE's `-1000`).
	float         SpatialFilterDepthWeightScale = 1000.0f;
	/// @brief The bilateral filter's normal cutoff: a neighbour past this angle contributes EXACTLY 0.
	///
	/// This is the "no cross-wall light leak" guarantee in one number: a wall perpendicular to the
	/// probe's floor is `90` degrees away, so its weight is zero by construction rather than by luck.
	float         SpatialFilterNormalThresholdDegrees = 25.0f;
	/// @brief The bilateral filter's relative depth cutoff (a neighbour past it contributes exactly 0).
	float         SpatialFilterDepthThreshold = 0.15f;
	/// @brief The sun disk folded into the sky rung (`pow(cos, sharpness) * SunColorHdr`).
	float         SunDiskSharpness      = 64.0f;
	bool          bEnableSpatialFilter  = true;
	bool          bEnableTemporalAccumulation = true;
	bool          bEnableSkyShFallback  = true;

	/// @brief Clamps every field into its legal range (the module calls this on `Set`).
	[[nodiscard]] FScreenProbeGatherConfig GetSanitized() const noexcept
	{
		FScreenProbeGatherConfig Out = *this;
		Out.DownsampleFactor = (std::max)(4u, (std::min)(Out.DownsampleFactor, 64u));
		Out.OctahedronResolution = (std::max)(2u, (std::min)(Out.OctahedronResolution, 16u));
		Out.MaxFramesAccumulated = (std::max)(1u, (std::min)(Out.MaxFramesAccumulated, 64u));
		Out.ScreenTraceSteps = (std::max)(1u, (std::min)(Out.ScreenTraceSteps, 128u));
		Out.SpatialFilterKernelRadius = (std::min)(Out.SpatialFilterKernelRadius, 4u);
		Out.NormalThresholdDegrees = (std::max)(1.0f, (std::min)(Out.NormalThresholdDegrees, 90.0f));
		Out.RelativeDepthThreshold = (std::max)(1.0e-5f, (std::min)(Out.RelativeDepthThreshold, 1.0f));
		Out.ProbeMaxTraceDistance = (std::max)(0.1f, Out.ProbeMaxTraceDistance);
		Out.ScreenTraceStrideScale = (std::max)(1.01f, (std::min)(Out.ScreenTraceStrideScale, 4.0f));
		Out.ScreenTraceThicknessScale =
			(std::max)(0.01f, (std::min)(Out.ScreenTraceThicknessScale, 32.0f));
		Out.SpatialFilterDepthWeightScale = (std::max)(0.0f, Out.SpatialFilterDepthWeightScale);
		Out.SpatialFilterNormalThresholdDegrees =
			(std::max)(0.5f, (std::min)(Out.SpatialFilterNormalThresholdDegrees, 180.0f));
		Out.SpatialFilterDepthThreshold =
			(std::max)(1.0e-5f, (std::min)(Out.SpatialFilterDepthThreshold, 10.0f));
		Out.SunDiskSharpness = (std::max)(1.0f, (std::min)(Out.SunDiskSharpness, 4096.0f));
		return Out;
	}

	/// @brief How many probes a viewport needs along X (`ceil(W / DownsampleFactor)`).
	[[nodiscard]] std::uint32_t GetProbeCountX(std::uint32_t ViewportWidth) const noexcept
	{
		const std::uint32_t Stride = (std::max)(1u, DownsampleFactor);
		return (ViewportWidth == 0u) ? 0u : ((ViewportWidth + Stride - 1u) / Stride);
	}

	/// @brief How many probes a viewport needs along Y (`ceil(H / DownsampleFactor)`).
	[[nodiscard]] std::uint32_t GetProbeCountY(std::uint32_t ViewportHeight) const noexcept
	{
		const std::uint32_t Stride = (std::max)(1u, DownsampleFactor);
		return (ViewportHeight == 0u) ? 0u : ((ViewportHeight + Stride - 1u) / Stride);
	}

	/// @brief Texels one probe's radiance map holds (`Resolution^2`).
	[[nodiscard]] std::uint32_t GetTexelCountPerProbe() const noexcept
	{
		const std::uint32_t Edge = (std::max)(1u, OctahedronResolution);
		return Edge * Edge;
	}
};

/// @brief One probe: where it is, which way it faces, and how far away its surface is.
struct FScreenProbeSample
{
	FVec3 WorldPosition{};
	FVec3 WorldNormal{ 0.0f, 1.0f, 0.0f };
	/// @brief The probe's LINEAR view depth (world units, `> 0`; `<= 0` means "no surface").
	float SceneDepth = 0.0f;
	bool  bValid = false;
};

/// @brief The second rung of the trace ladder: a MeshCard / SurfaceCache radiance query.
///
/// A plain function pointer (never `std::function`) because the header is included by a cook process: a
/// caller with a card atlas supplies its own sampler, and a caller without one leaves `Trace == nullptr`
/// and the ladder skips straight to the sky -- which is exactly UE's "no
/// `SCENE_TRACE_MESH_SDFS` -> `ConeTraceLumenSceneCards` compiles to nothing" degrade.
struct FScreenProbeCardTraceContext
{
	void* UserData = nullptr;

	/// @brief `true` when the ray hit a card. `OutRadiance` (HDR) and `OutHitDistance` are then valid.
	bool (*Trace)(void* InUserData, const FVec3& Origin, const FVec3& Direction, float MaxDistance,
		FVec3& OutRadiance, float& OutHitDistance) = nullptr;
};

/// @brief One frame's SPG inputs. The `Cpu*` members feed the CPU reference; the GPU pass binds
///        textures instead and ignores them (this keeps ONE desc for both halves of the mechanism).
struct FScreenProbeGatherDesc
{
	std::uint32_t ViewportWidth  = 0;
	std::uint32_t ViewportHeight = 0;

	/// @brief The CURRENT and PREVIOUS view-projection (the only matrix the reprojection needs).
	FMat4 ViewProj{};
	FMat4 PrevViewProj{};

	/// @brief The camera basis. Rays are built analytically from it, so no inverse projection exists.
	FVec3 CameraWorldPosition{};
	FVec3 CameraForward{ 0.0f, 0.0f, -1.0f };
	FVec3 CameraRight{ 1.0f, 0.0f, 0.0f };
	FVec3 CameraUp{ 0.0f, 1.0f, 0.0f };
	float TanHalfFovY = 1.0f;
	float Aspect      = 1.0f;
	float NearPlane   = 0.1f;
	float FarPlane    = 1000.0f;

	FVec3 SunDirection{ 0.0f, 1.0f, 0.0f };
	FVec3 SunColorHdr{ 0.0f, 0.0f, 0.0f };
	FSkySh9 SkySh{};

	bool          bResetHistory = false;
	std::uint64_t FrameIndex    = 0;

	/// @brief GPU inputs: the depth (`R32_SFloat`, reverse-Z device Z) and the colour the screen march
	///        samples. The CPU reference ignores both and reads `CpuSceneDepth` / `CpuSceneRadiance`.
	FRHITextureHandle DepthTexture{};
	FRHITextureHandle SceneColorTexture{};

	/// @brief CPU reference: the scene's LINEAR view depth (`ViewportWidth * ViewportHeight`).
	std::span<const float> CpuSceneDepth;
	/// @brief CPU reference: the HDR colour the screen march samples (may be empty: then 0).
	std::span<const FVec3> CpuSceneRadiance;
	/// @brief CPU reference: the MeshCard rung (may be left empty: the ladder skips it).
	FScreenProbeCardTraceContext CpuCardTrace{};
};

/// @brief The CPU mirror of the GPU probe atlas: probes, their radiance and their temporal history.
struct FScreenProbeGatherState
{
	std::uint32_t ProbesX = 0;
	std::uint32_t ProbesY = 0;
	std::uint32_t ViewportWidth  = 0;
	std::uint32_t ViewportHeight = 0;
	std::uint32_t OctahedronResolution = KScreenProbeOctahedronResolution;

	/// @brief `ProbesX * ProbesY` probe samples (position / normal / depth / validity).
	std::vector<FScreenProbeSample> Probes;
	/// @brief `Probes * Resolution^2` radiance texels, X fastest then Y then the probe.
	std::vector<FVec3> Radiance;
	/// @brief The previous frame's radiance atlas (the temporal source).
	std::vector<FVec3> HistoryRadiance;
	/// @brief The previous frame's probe samples (the reprojection's depth / normal oracle).
	std::vector<FScreenProbeSample> HistoryProbes;
	/// @brief Per-probe `NumFramesAccumulated` (`0` = no history, the first frame writes `1`).
	std::vector<float> NumFramesAccumulated;

	FSkySh9 SkySh{};
	std::uint64_t FrameIndex = 0;
	bool bHistoryValid = false;
	/// @brief How many probes the last pass answered from each rung (the ladder's observables).
	std::uint32_t ScreenHitCount = 0;
	std::uint32_t CardHitCount   = 0;
	std::uint32_t SkyHitCount    = 0;
	std::uint32_t MissCount      = 0;

	[[nodiscard]] std::uint32_t GetProbeCount() const noexcept
	{
		return static_cast<std::uint32_t>(Probes.size());
	}

	[[nodiscard]] std::uint32_t GetProbeIndex(std::uint32_t X, std::uint32_t Y) const noexcept
	{
		return (ProbesX == 0u) ? KSurfaceCacheInvalidIndex : (Y * ProbesX + X);
	}

	[[nodiscard]] std::uint32_t GetTexelsPerProbe() const noexcept
	{
		const std::uint32_t Edge = (std::max)(1u, OctahedronResolution);
		return Edge * Edge;
	}

	[[nodiscard]] std::uint32_t GetRadianceTexelCount() const noexcept
	{
		return GetProbeCount() * GetTexelsPerProbe();
	}

	/// @brief The atlas texel index of `(Probe, TexelX, TexelY)`.
	[[nodiscard]] std::uint32_t GetRadianceTexelIndex(std::uint32_t Probe, std::uint32_t TexelX,
		std::uint32_t TexelY) const noexcept
	{
		const std::uint32_t Edge = (std::max)(1u, OctahedronResolution);
		return Probe * (Edge * Edge) + OctahedronTexelIndex(TexelX, TexelY, Edge);
	}

	/// @brief The probe atlas's 2D extent (`ProbesX * Resolution x ProbesY * Resolution`).
	[[nodiscard]] std::uint32_t GetAtlasWidth() const noexcept
	{
		return ProbesX * (std::max)(1u, OctahedronResolution);
	}

	[[nodiscard]] std::uint32_t GetAtlasHeight() const noexcept
	{
		return ProbesY * (std::max)(1u, OctahedronResolution);
	}

	/// @brief Drops the history (a teleport / a resolution change / the first frame).
	void ResetHistory() noexcept
	{
		HistoryRadiance.clear();
		HistoryProbes.clear();
		NumFramesAccumulated.assign(Probes.size(), 0.0f);
		bHistoryValid = false;
	}
};

/// @brief The linear view depth -> Vulkan reverse-Z device Z (`FMat4::Perspective`'s own convention).
///
/// `deviceZ = F*N / ((F - N) * depth) - N / (F - N)`, i.e. `1.0` at the near plane and `0.0` at the far
/// plane. The CPU half of the mechanism works in LINEAR depth (it is what a caller has); the GPU half
/// works in device Z (it is what the depth attachment holds). This pair is the ONE bridge between them,
/// which is why it is public: the acceptance suite grades the round trip instead of hoping.
[[nodiscard]] inline float ScreenProbeLinearDepthToDeviceZ(float LinearDepth, float NearPlane,
	float FarPlane) noexcept
{
	const float Near = (NearPlane > 0.0f) ? NearPlane : 0.001f;
	const float Far  = (FarPlane > Near) ? FarPlane : (Near + 1.0f);
	if (!(LinearDepth > 0.0f))
	{
		return 0.0f;
	}
	const float Denom = Far - Near;
	return (Far * Near) / (Denom * LinearDepth) - Near / Denom;
}

/// @brief The exact inverse of `ScreenProbeLinearDepthToDeviceZ`.
[[nodiscard]] inline float ScreenProbeDeviceZToLinearDepth(float DeviceZ, float NearPlane,
	float FarPlane) noexcept
{
	const float Near = (NearPlane > 0.0f) ? NearPlane : 0.001f;
	const float Far  = (FarPlane > Near) ? FarPlane : (Near + 1.0f);
	const float Denom = Far - Near;
	const float Scale = DeviceZ + Near / Denom;
	if (!(Scale > 1.0e-9f))
	{
		return 0.0f;
	}
	return (Far * Near) / (Denom * Scale);
}

/// @brief The WORLD direction of the ray through the CENTRE of pixel `(PixelX, PixelY)`.
///
/// Built from the camera BASIS, never from an inverse projection: `x_view = ndc.x * Aspect * tan * d`,
/// `y_view = -ndc.y * tan * d` (Vulkan's Y-down NDC), `forward = d`. That makes the CPU ray and the GLSL
/// ray the same expression, which is what lets the acceptance suite compare a CPU trace against a GPU
/// trace without an epsilon the size of the projection convention.
[[nodiscard]] inline FVec3 ScreenProbePixelDirection(const FScreenProbeGatherDesc& Desc, float PixelX,
	float PixelY) noexcept
{
	const float Width  = static_cast<float>((std::max)(Desc.ViewportWidth, 1u));
	const float Height = static_cast<float>((std::max)(Desc.ViewportHeight, 1u));
	const float Tan    = (Desc.TanHalfFovY > 1.0e-6f) ? Desc.TanHalfFovY : 1.0f;
	const float Aspect = (Desc.Aspect > 1.0e-6f) ? Desc.Aspect : 1.0f;
	const float NdcX   = 2.0f * (PixelX + 0.5f) / Width - 1.0f;
	const float NdcY   = 2.0f * (PixelY + 0.5f) / Height - 1.0f;
	const FVec3 Direction = Desc.CameraForward
		+ Desc.CameraRight * (NdcX * Aspect * Tan)
		+ Desc.CameraUp * (-NdcY * Tan);
	const FVec3 Unit = Direction.Normalized();
	return (Unit.LengthSq() > 0.0f) ? Unit : FVec3{ 0.0f, 0.0f, -1.0f };
}

/// @brief The WORLD position of a pixel's surface at a LINEAR view depth (the forward-z convention).
///
/// `ScreenProbePixelDirection` is UNIT length, so a point at ray-distance `d` is `eye + Dir * d`; a point
/// at FORWARD depth `z` is `eye + Dir * (z / dot(Dir, Forward))`. Every depth in this mechanism is a
/// forward depth (it is what `FMat4::Perspective`'s `w` is, and what `ScreenProbeWorldToUv` returns), so
/// this one helper is the only place the cosine correction lives. Getting it wrong is a systematic
/// radial error that grows with the field of view and would make every reprojection drift.
[[nodiscard]] inline bool ScreenProbePixelWorldPosition(const FScreenProbeGatherDesc& Desc, float PixelX,
	float PixelY, float LinearDepth, FVec3& OutWorld) noexcept
{
	const FVec3 Direction = ScreenProbePixelDirection(Desc, PixelX, PixelY);
	const float Cosine = Direction.Dot(Desc.CameraForward);
	if (!(Cosine > 1.0e-6f))
	{
		return false;
	}
	OutWorld = Desc.CameraWorldPosition + Direction * (LinearDepth / Cosine);
	return true;
}

/// @brief Projects a world position into `[0, 1]` screen UV + its linear view depth.
///
/// @return `false` when the point is behind the camera (`w <= 0`), in which case nothing is written.
[[nodiscard]] inline bool ScreenProbeWorldToUv(const FScreenProbeGatherDesc& Desc, const FVec3& World,
	FVec2& OutUv, float& OutLinearDepth) noexcept
{
	const FVec3 Relative = World - Desc.CameraWorldPosition;
	const float Forward  = Relative.Dot(Desc.CameraForward);
	if (!(Forward > 1.0e-6f))
	{
		return false;
	}
	const float Tan    = (Desc.TanHalfFovY > 1.0e-6f) ? Desc.TanHalfFovY : 1.0f;
	const float Aspect = (Desc.Aspect > 1.0e-6f) ? Desc.Aspect : 1.0f;
	const float XView  = Relative.Dot(Desc.CameraRight);
	const float YView  = Relative.Dot(Desc.CameraUp);
	const float NdcX   = XView / (Aspect * Tan * Forward);
	const float NdcY   = -YView / (Tan * Forward);
	OutUv = FVec2{ NdcX * 0.5f + 0.5f, NdcY * 0.5f + 0.5f };
	OutLinearDepth = Forward;
	return true;
}

/// @brief The history rejection for one probe: UE's 45-degree normal cone plus a relative depth band.
struct FScreenProbeReprojection
{
	FVec2 Uv{};
	std::uint32_t ProbeX = 0;
	std::uint32_t ProbeY = 0;
	/// @brief `true` when the reprojected history probe is inside the grid AND passed both rejections.
	bool  bValid = false;
	float RelativeDepthDifference = 0.0f;
	float NormalAngleDegrees      = 180.0f;
};

/// @brief Reproduces one probe's history location and decides whether the history may be reused.
[[nodiscard]] inline FScreenProbeReprojection ReprojectScreenProbe(const FScreenProbeGatherConfig& Config,
	const FScreenProbeGatherDesc& Desc, const FScreenProbeGatherState& State,
	const FScreenProbeSample& Probe) noexcept
{
	FScreenProbeReprojection Result;
	if (!Probe.bValid || State.ProbesX == 0u || State.ProbesY == 0u)
	{
		return Result;
	}
	// The probe's screen position: its own pixel CENTRE projected with this frame's matrix, then moved
	// into the previous frame by `PrevViewProj`. Using `PrevViewProj` on the WORLD position (rather than
	// a screen-space delta) is what makes the reprojection correct under a camera rotation as well as a
	// translation -- a delta-based reprojection loses the rotation entirely.
	FVec2 CurrentUv{};
	float CurrentDepth = 0.0f;
	if (!ScreenProbeWorldToUv(Desc, Probe.WorldPosition, CurrentUv, CurrentDepth))
	{
		return Result;
	}
	(void)CurrentUv;
	const FVec4 Clip = Desc.PrevViewProj * FVec4{ Probe.WorldPosition.X, Probe.WorldPosition.Y,
		Probe.WorldPosition.Z, 1.0f };
	if (!(Clip.W > 1.0e-6f))
	{
		return Result;
	}
	const FVec2 Ndc{ Clip.X / Clip.W, Clip.Y / Clip.W };
	Result.Uv = FVec2{ Ndc.X * 0.5f + 0.5f, Ndc.Y * 0.5f + 0.5f };
	if (Result.Uv.X < 0.0f || Result.Uv.Y < 0.0f || Result.Uv.X >= 1.0f || Result.Uv.Y >= 1.0f)
	{
		return Result;
	}

	const std::uint32_t Stride = (std::max)(1u, Config.DownsampleFactor);
	const std::uint32_t Width  = (std::max)(State.ViewportWidth, 1u);
	const std::uint32_t Height = (std::max)(State.ViewportHeight, 1u);
	const float PixelX = (std::min)(Result.Uv.X * static_cast<float>(Width), static_cast<float>(Width - 1u));
	const float PixelY = (std::min)(Result.Uv.Y * static_cast<float>(Height), static_cast<float>(Height - 1u));
	Result.ProbeX = (std::min)(static_cast<std::uint32_t>(PixelX) / Stride, State.ProbesX - 1u);
	Result.ProbeY = (std::min)(static_cast<std::uint32_t>(PixelY) / Stride, State.ProbesY - 1u);

	const std::uint32_t HistoryIndex = Result.ProbeY * State.ProbesX + Result.ProbeX;
	if (HistoryIndex >= State.HistoryProbes.size() || !State.HistoryProbes[HistoryIndex].bValid)
	{
		return Result;
	}
	const FScreenProbeSample& History = State.HistoryProbes[HistoryIndex];

	const float ReferenceDepth = (std::max)(Probe.SceneDepth, 1.0e-4f);
	Result.RelativeDepthDifference = std::fabs(History.SceneDepth - Probe.SceneDepth) / ReferenceDepth;
	const float Cosine = (std::max)(-1.0f, (std::min)(Probe.WorldNormal.Dot(History.WorldNormal), 1.0f));
	Result.NormalAngleDegrees = std::acos(Cosine) * (180.0f / 3.14159265358979323846f);

	if (!(Result.RelativeDepthDifference <= Config.RelativeDepthThreshold))
	{
		return Result;
	}
	if (!(Result.NormalAngleDegrees <= Config.NormalThresholdDegrees))
	{
		return Result;
	}
	Result.bValid = true;
	return Result;
}

/// @brief The bilateral DEPTH weight (`exp2(-Scale * rel^2)` with a hard cutoff, UE's `-1000000`).
///
/// The hard cutoff matters more than the exponent: `exp2(-1000 * 0.36)` already underflows to `0` in
/// binary32, but a caller is allowed to lower `Scale`, and without the cutoff a cross-wall pair would
/// then contribute a small-but-NON-ZERO amount -- which is precisely the light leak the filter exists to
/// prevent. Returning exactly `0.0f` past `Threshold` makes the guarantee structural.
[[nodiscard]] inline float ScreenProbeBilateralDepthWeight(float CenterDepth, float NeighborDepth,
	float RelativeThreshold, float WeightScale) noexcept
{
	const float Reference = (std::max)(CenterDepth, 1.0e-4f);
	const float Difference = std::fabs(NeighborDepth - CenterDepth) / Reference;
	if (!(Difference <= (std::max)(1.0e-5f, RelativeThreshold)))
	{
		return 0.0f;
	}
	const float Scaled = (std::max)(0.0f, WeightScale);
	const float Value  = std::exp2(-Scaled * Difference * Difference);
	return std::isfinite(Value) ? Value : 0.0f;
}

/// @brief The bilateral NORMAL weight: `1 - saturate(angle / Threshold)`, EXACTLY `0` past the cutoff.
///
/// UE's `LumenReflectionDenoiserSpatial.usf:121` form (`1 - saturate(Angle / LobeHalfAngle)`), with a
/// configurable cone instead of the lobe half angle. A wall at 90 degrees to the probe's own surface is
/// therefore rejected identically by the CPU reference and by the GLSL twin.
[[nodiscard]] inline float ScreenProbeBilateralNormalWeight(const FVec3& CenterNormal,
	const FVec3& NeighborNormal, float ThresholdDegrees) noexcept
{
	const float Cosine = (std::max)(-1.0f, (std::min)(CenterNormal.Dot(NeighborNormal), 1.0f));
	const float Angle  = std::acos(Cosine) * (180.0f / 3.14159265358979323846f);
	const float Limit  = (std::max)(1.0e-3f, ThresholdDegrees);
	const float Ratio  = Angle / Limit;
	if (!(Ratio < 1.0f))
	{
		return 0.0f;
	}
	return 1.0f - Ratio;
}

/// @brief One texel of the spatial bilateral filter, averaged over the `(2R+1)^2` probe neighbourhood.
///
/// @param RawRadiance The TRACED atlas (before filtering), `State.GetRadianceTexelCount()` texels.
/// @param State       The probe set the atlas belongs to (its geometry is the filter's guide).
/// @param CenterProbe The probe being filtered.
[[nodiscard]] inline FVec3 ScreenProbeFilterTexel(std::span<const FVec3> RawRadiance,
	const FScreenProbeGatherState& State, const FScreenProbeGatherConfig& Config,
	std::uint32_t CenterProbe, std::uint32_t TexelX, std::uint32_t TexelY) noexcept
{
	const std::uint32_t Edge = (std::max)(1u, State.OctahedronResolution);
	if (CenterProbe >= State.Probes.size() || RawRadiance.size() < State.GetRadianceTexelCount())
	{
		return FVec3{ 0.0f, 0.0f, 0.0f };
	}
	const FScreenProbeSample& Center = State.Probes[CenterProbe];
	if (!Center.bValid || !Config.bEnableSpatialFilter || Config.SpatialFilterKernelRadius == 0u)
	{
		return RawRadiance[State.GetRadianceTexelIndex(CenterProbe, TexelX, TexelY)];
	}

	const std::uint32_t Radius   = (std::min)(Config.SpatialFilterKernelRadius, 4u);
	const std::uint32_t CenterX  = (State.ProbesX == 0u) ? 0u : (CenterProbe % State.ProbesX);
	const std::uint32_t CenterY  = (State.ProbesX == 0u) ? 0u : (CenterProbe / State.ProbesX);

	FVec3 Accumulator{ 0.0f, 0.0f, 0.0f };
	float WeightSum = 0.0f;
	for (std::uint32_t OffsetY = 0; OffsetY <= 2u * Radius; ++OffsetY)
	{
		for (std::uint32_t OffsetX = 0; OffsetX <= 2u * Radius; ++OffsetX)
		{
			const std::int32_t SignedX = static_cast<std::int32_t>(CenterX)
				+ static_cast<std::int32_t>(OffsetX) - static_cast<std::int32_t>(Radius);
			const std::int32_t SignedY = static_cast<std::int32_t>(CenterY)
				+ static_cast<std::int32_t>(OffsetY) - static_cast<std::int32_t>(Radius);
			if (SignedX < 0 || SignedY < 0 || SignedX >= static_cast<std::int32_t>(State.ProbesX)
				|| SignedY >= static_cast<std::int32_t>(State.ProbesY))
			{
				continue;
			}
			const std::uint32_t NeighborIndex = static_cast<std::uint32_t>(SignedY) * State.ProbesX
				+ static_cast<std::uint32_t>(SignedX);
			const FScreenProbeSample& Neighbor = State.Probes[NeighborIndex];
			if (!Neighbor.bValid)
			{
				continue;
			}
			const float DepthWeight = ScreenProbeBilateralDepthWeight(Center.SceneDepth,
				Neighbor.SceneDepth, Config.SpatialFilterDepthThreshold,
				Config.SpatialFilterDepthWeightScale);
			if (DepthWeight <= 0.0f)
			{
				continue;
			}
			const float NormalWeight = ScreenProbeBilateralNormalWeight(Center.WorldNormal,
				Neighbor.WorldNormal, Config.SpatialFilterNormalThresholdDegrees);
			if (NormalWeight <= 0.0f)
			{
				continue;
			}
			// A unit Gaussian on the PROBE distance so the kernel is a real spatial filter, not a box.
			const float DistanceSq = static_cast<float>((OffsetX > Radius ? OffsetX - Radius : Radius - OffsetX)
					* (OffsetX > Radius ? OffsetX - Radius : Radius - OffsetX)
				+ (OffsetY > Radius ? OffsetY - Radius : Radius - OffsetY)
					* (OffsetY > Radius ? OffsetY - Radius : Radius - OffsetY));
			const float SpatialWeight = std::exp2(-DistanceSq);
			const float Weight = DepthWeight * NormalWeight * SpatialWeight;
			if (!(Weight > 0.0f))
			{
				continue;
			}
			const FVec3& Tap = RawRadiance[State.GetRadianceTexelIndex(NeighborIndex, TexelX, TexelY)];
			Accumulator += Tap * Weight;
			WeightSum += Weight;
		}
	}
	if (!(WeightSum > 1.0e-8f))
	{
		return RawRadiance[State.GetRadianceTexelIndex(CenterProbe, TexelX, TexelY)];
	}
	(void)Edge;
	return Accumulator / WeightSum;
}

/// @brief One screen probe ray's answer, with the rung that produced it.
struct FScreenProbeTraceResult
{
	FVec3 Radiance{ 0.0f, 0.0f, 0.0f };
	float HitDistance = 0.0f;
	std::uint32_t StepCount = 0;
	EScreenProbeHitType HitType = EScreenProbeHitType::Miss;
};

/// @brief The sky radiance in a direction: the L2 SH plus the analytic sun disk (the third rung).
[[nodiscard]] inline FVec3 ScreenProbeSkyRadiance(const FScreenProbeGatherConfig& Config,
	const FScreenProbeGatherDesc& Desc, const FVec3& Direction) noexcept
{
	FVec3 Radiance = Config.bEnableSkyShFallback ? EvaluateSkyShRadiance(Desc.SkySh, Direction)
												 : FVec3{ 0.0f, 0.0f, 0.0f };
	const FVec3 SunDirection = Desc.SunDirection.Normalized();
	if (!(SunDirection.LengthSq() > 0.0f))
	{
		return Radiance;
	}
	const float Cosine = (std::max)(0.0f, Direction.Normalized().Dot(SunDirection));
	const float Lobe   = std::pow(Cosine, (std::max)(1.0f, Config.SunDiskSharpness));
	Radiance += Desc.SunColorHdr * Lobe;
	return Radiance;
}

/// @brief The trace ladder for ONE probe ray: screen march -> MeshCard -> L2 sky SH.
///
/// Ported from the structure of UE 5.6 `LumenSoftwareRayTracing.ush:828-895` (`ConeTraceLumenScene`):
/// `ConeTraceLumenSceneCards` -> `ConeTraceLumenSceneHeightfields` -> `ConeTraceLumenSceneVoxels`, where
/// `CalculateVoxelTraceStartDistance` decides which rung may still contribute. Here the rungs are the
/// screen-buffer march (the cheapest, most detailed near field), the MeshCard radiance query (what the
/// screen does not show) and the L2 sky SH (the infinite fallback).
///
/// The march itself is UE's `ScreenProbeIntegrateCS` depth-weight kernel: a step counts as a hit when the
/// ray is BEHIND the depth buffer's surface by more than `Thickness` (`rayDepth > surfaceDepth +
/// thickness`), which is the standard thin-surface acceptance rule.
[[nodiscard]] inline FScreenProbeTraceResult ScreenProbeTraceLadder(const FScreenProbeGatherConfig& Config,
	const FScreenProbeGatherDesc& Desc, const FScreenProbeSample& Probe, const FVec3& Direction) noexcept
{
	FScreenProbeTraceResult Result;
	if (!Probe.bValid)
	{
		Result.Radiance = ScreenProbeSkyRadiance(Config, Desc, Direction);
		Result.HitType  = EScreenProbeHitType::Sky;
		return Result;
	}

	const std::uint32_t Width  = (std::max)(Desc.ViewportWidth, 1u);
	const std::uint32_t Height = (std::max)(Desc.ViewportHeight, 1u);
	const bool bHasScreen = Desc.CpuSceneDepth.size()
		== static_cast<std::size_t>(Width) * static_cast<std::size_t>(Height);

	// ── Rung 1: the screen-space march ────────────────────────────────────────────────────────────
	if (bHasScreen)
	{
		// Start offset along the normal (UE's `GetCardBiasForShadowing` analogue): a ray that starts
		// exactly on the surface immediately re-hits its own depth.
		const float StartBias = (std::max)(0.01f, Probe.SceneDepth * 0.002f);
		const FVec3 Origin = Probe.WorldPosition + Probe.WorldNormal * StartBias;
		const float MaxDistance = (std::max)(0.1f, Config.ProbeMaxTraceDistance);
		const float StrideScale = (std::max)(1.01f, Config.ScreenTraceStrideScale);
		const std::uint32_t Steps = (std::max)(1u, Config.ScreenTraceSteps);

		// THE CROSSING RULE, and why it is not optional.
		//
		// A depth-only comparison (`rayDepth > surfaceDepth + thickness`) produces a FALSE hit the moment a
		// ray travels away from a RECEDING surface: an upward ray from a floor point sees the floor's own
		// depth fall away under it, so every step looks "behind the surface". The ray must therefore have
		// been in FRONT of the surface on the previous step for a hit to count. A ray that starts INTO the
		// surface (its direction has a negative dot with the probe normal) is the one exception: it really
		// is inside the surface, so it is a hit at once.
		bool bPreviousInFront = (Direction.Dot(Probe.WorldNormal) < 0.0f);
		float Travel = (std::max)(0.05f, Probe.SceneDepth * 0.01f);
		float Stride = (std::max)(0.05f, Travel);
		for (std::uint32_t Step = 0; Step < Steps; ++Step)
		{
			++Result.StepCount;
			if (!(Travel < MaxDistance))
			{
				break;
			}
			const FVec3 Sample = Origin + Direction * Travel;
			FVec2 Uv{};
			float RayDepth = 0.0f;
			if (!ScreenProbeWorldToUv(Desc, Sample, Uv, RayDepth))
			{
				break; // behind the camera: the screen rung is over for this ray
			}
			if (Uv.X < 0.0f || Uv.Y < 0.0f || Uv.X >= 1.0f || Uv.Y >= 1.0f)
			{
				break; // left the screen: the screen rung is over for this ray
			}
			const std::uint32_t PixelX = (std::min)(static_cast<std::uint32_t>(Uv.X * static_cast<float>(Width)),
				Width - 1u);
			const std::uint32_t PixelY = (std::min)(static_cast<std::uint32_t>(Uv.Y * static_cast<float>(Height)),
				Height - 1u);
			const float SurfaceDepth = Desc.CpuSceneDepth[static_cast<std::size_t>(PixelY) * Width + PixelX];
			const float Thickness = (std::max)(0.02f, Stride * Config.ScreenTraceThicknessScale);
			const bool bBehind = (SurfaceDepth > 0.0f) && (RayDepth > SurfaceDepth + Thickness);
			if (bBehind && bPreviousInFront)
			{
				const std::size_t Index = static_cast<std::size_t>(PixelY) * Width + PixelX;
				Result.Radiance = (Index < Desc.CpuSceneRadiance.size())
					? Desc.CpuSceneRadiance[Index] : FVec3{ 0.0f, 0.0f, 0.0f };
				Result.HitDistance = Travel;
				Result.HitType = EScreenProbeHitType::Screen;
				return Result;
			}
			bPreviousInFront = !bBehind;
			Travel += Stride;
			Stride *= StrideScale;
		}
	}

	// ── Rung 2: the MeshCard / SurfaceCache radiance query ────────────────────────────────────────
	if (Desc.CpuCardTrace.Trace != nullptr)
	{
		FVec3 CardRadiance{ 0.0f, 0.0f, 0.0f };
		float CardDistance = 0.0f;
		if (Desc.CpuCardTrace.Trace(Desc.CpuCardTrace.UserData, Probe.WorldPosition, Direction,
				(std::max)(0.1f, Config.ProbeMaxTraceDistance), CardRadiance, CardDistance))
		{
			Result.Radiance = CardRadiance;
			Result.HitDistance = CardDistance;
			Result.HitType = EScreenProbeHitType::Card;
			return Result;
		}
	}

	// ── Rung 3: the L2 sky SH (plus the analytic sun disk) ───────────────────────────────────────
	Result.Radiance = ScreenProbeSkyRadiance(Config, Desc, Direction);
	Result.HitDistance = (std::max)(0.1f, Config.ProbeMaxTraceDistance);
	Result.HitType = EScreenProbeHitType::Sky;
	return Result;
}

/// @brief Rebuilds the probe grid from the depth buffer (the 16 px downsample, UE's placement).
///
/// The probe sits at the CENTRE pixel of its `16 x 16` tile, its world position comes from that pixel's
/// linear depth along the analytic pixel ray, and its normal is the cross product of the two depth-derived
/// world tangents (so a floor gets `+Y`, a wall gets its own facing direction, and a depth discontinuity
/// gets a degenerate normal that the caller's `IsSane` check rejects).
[[nodiscard]] inline bool BuildScreenProbeGrid(const FScreenProbeGatherConfig& Config,
	const FScreenProbeGatherDesc& Desc, std::vector<FScreenProbeSample>& OutProbes)
{
	const std::uint32_t Width  = Desc.ViewportWidth;
	const std::uint32_t Height = Desc.ViewportHeight;
	if (Width == 0u || Height == 0u
		|| Desc.CpuSceneDepth.size() < static_cast<std::size_t>(Width) * Height)
	{
		return false;
	}
	const std::uint32_t ProbesX = Config.GetProbeCountX(Width);
	const std::uint32_t ProbesY = Config.GetProbeCountY(Height);
	if (ProbesX == 0u || ProbesY == 0u)
	{
		return false;
	}
	const std::uint32_t Stride = (std::max)(1u, Config.DownsampleFactor);

	OutProbes.assign(static_cast<std::size_t>(ProbesX) * ProbesY, FScreenProbeSample{});

	const auto WorldAt = [&](std::uint32_t PixelX, std::uint32_t PixelY, FVec3& OutWorld,
		float& OutDepth) noexcept
	{
		const std::uint32_t ClampedX = (std::min)(PixelX, Width - 1u);
		const std::uint32_t ClampedY = (std::min)(PixelY, Height - 1u);
		const float Depth = Desc.CpuSceneDepth[static_cast<std::size_t>(ClampedY) * Width + ClampedX];
		OutDepth = Depth;
		if (!(Depth > 0.0f))
		{
			OutWorld = FVec3{ 0.0f, 0.0f, 0.0f };
			return false;
		}
		return ScreenProbePixelWorldPosition(Desc, static_cast<float>(ClampedX),
			static_cast<float>(ClampedY), Depth, OutWorld);
	};

	for (std::uint32_t ProbeY = 0; ProbeY < ProbesY; ++ProbeY)
	{
		for (std::uint32_t ProbeX = 0; ProbeX < ProbesX; ++ProbeX)
		{
			const std::uint32_t PixelX = (std::min)(ProbeX * Stride + Stride / 2u, Width - 1u);
			const std::uint32_t PixelY = (std::min)(ProbeY * Stride + Stride / 2u, Height - 1u);
			FScreenProbeSample Sample;
			FVec3 Center{};
			float CenterDepth = 0.0f;
			if (!WorldAt(PixelX, PixelY, Center, CenterDepth))
			{
				// No surface under the probe: it stays invalid, and the gather writes the sky term only.
				OutProbes[static_cast<std::size_t>(ProbeY) * ProbesX + ProbeX] = Sample;
				continue;
			}
			FVec3 Left{}, Right{}, Down{}, Up{};
			float DepthLeft = 0.0f;
			float DepthRight = 0.0f;
			float DepthDown = 0.0f;
			float DepthUp = 0.0f;
			const std::uint32_t Step = (std::max)(1u, Stride / 4u);
			const bool bLeft  = WorldAt((PixelX > Step) ? PixelX - Step : 0u, PixelY, Left, DepthLeft);
			const bool bRight = WorldAt(PixelX + Step, PixelY, Right, DepthRight);
			const bool bDown  = WorldAt(PixelX, (PixelY > Step) ? PixelY - Step : 0u, Down, DepthDown);
			const bool bUp    = WorldAt(PixelX, PixelY + Step, Up, DepthUp);
			(void)DepthLeft;
			(void)DepthRight;
			(void)DepthDown;
			(void)DepthUp;

			FVec3 Normal = FVec3{ 0.0f, 1.0f, 0.0f };
			if (bLeft && bRight && bDown && bUp)
			{
				const FVec3 TangentX = Right - Left;
				const FVec3 TangentY = Up - Down;
				const FVec3 Cross = TangentX.Cross(TangentY);
				const FVec3 Unit = Cross.Normalized();
				if (Unit.LengthSq() > 0.0f)
				{
					// Face the normal TOWARDS the camera: a depth-derived normal's sign is arbitrary and
					// a back-facing normal would make the bilateral filter reject its own probe.
					const FVec3 ViewDirection = (Desc.CameraWorldPosition - Center).Normalized();
					Normal = (Unit.Dot(ViewDirection) < 0.0f) ? -Unit : Unit;
				}
			}
			Sample.WorldPosition = Center;
			Sample.WorldNormal   = Normal;
			Sample.SceneDepth    = CenterDepth;
			Sample.bValid        = true;
			OutProbes[static_cast<std::size_t>(ProbeY) * ProbesX + ProbeX] = Sample;
		}
	}
	return true;
}

/// @brief The full CPU screen-probe gather: build -> trace -> bilateral filter -> temporal accumulate.
///
/// In place on `State`: `State.HistoryRadiance` / `HistoryProbes` are the PREVIOUS frame (empty or
/// `bHistoryValid == false` on the first one), and the call publishes the new frame into `Radiance` /
/// `Probes` / `NumFramesAccumulated` and then moves it into the history. `bResetHistory` (or a shape
/// change) drops the history first, exactly like UE's `bResetTraces`.
[[nodiscard]] inline bool RunScreenProbeGatherCpu(const FScreenProbeGatherConfig& InConfig,
	const FScreenProbeGatherDesc& Desc, FScreenProbeGatherState& State)
{
	const FScreenProbeGatherConfig Config = InConfig.GetSanitized();
	const std::uint32_t ProbesX = Config.GetProbeCountX(Desc.ViewportWidth);
	const std::uint32_t ProbesY = Config.GetProbeCountY(Desc.ViewportHeight);
	if (ProbesX == 0u || ProbesY == 0u)
	{
		return false;
	}
	const std::uint32_t Edge = (std::max)(1u, Config.OctahedronResolution);
	const std::uint32_t ProbeCount = ProbesX * ProbesY;

	const bool bShapeChanged = (State.ProbesX != ProbesX) || (State.ProbesY != ProbesY)
		|| (State.OctahedronResolution != Edge) || (State.ViewportWidth != Desc.ViewportWidth)
		|| (State.ViewportHeight != Desc.ViewportHeight);
	if (bShapeChanged || Desc.bResetHistory)
	{
		State.ProbesX = ProbesX;
		State.ProbesY = ProbesY;
		State.OctahedronResolution = Edge;
		State.ViewportWidth = Desc.ViewportWidth;
		State.ViewportHeight = Desc.ViewportHeight;
		State.Probes.assign(ProbeCount, FScreenProbeSample{});
		State.Radiance.assign(static_cast<std::size_t>(ProbeCount) * Edge * Edge, FVec3{});
		State.HistoryRadiance.clear();
		State.HistoryProbes.clear();
		State.NumFramesAccumulated.assign(ProbeCount, 0.0f);
		State.bHistoryValid = false;
	}
	State.SkySh = Desc.SkySh;
	State.FrameIndex = Desc.FrameIndex;

	std::vector<FScreenProbeSample> CurrentProbes;
	if (!BuildScreenProbeGrid(Config, Desc, CurrentProbes))
	{
		return false;
	}

	// ── Trace every direction of every valid probe (the ladder) ──────────────────────────────────
	std::vector<FVec3> Raw(static_cast<std::size_t>(ProbeCount) * Edge * Edge, FVec3{});
	std::uint32_t ScreenHits = 0u;
	std::uint32_t CardHits   = 0u;
	std::uint32_t SkyHits    = 0u;
	std::uint32_t Misses     = 0u;
	for (std::uint32_t Probe = 0; Probe < ProbeCount; ++Probe)
	{
		const FScreenProbeSample& Sample = CurrentProbes[Probe];
		for (std::uint32_t TexelY = 0; TexelY < Edge; ++TexelY)
		{
			for (std::uint32_t TexelX = 0; TexelX < Edge; ++TexelX)
			{
				const FVec3 Direction = OctahedronTexelToDirection(TexelX, TexelY, Edge);
				const FScreenProbeTraceResult Result = ScreenProbeTraceLadder(Config, Desc, Sample, Direction);
				const std::size_t Index = static_cast<std::size_t>(Probe) * Edge * Edge
					+ OctahedronTexelIndex(TexelX, TexelY, Edge);
				Raw[Index] = Result.Radiance;
				if (TexelX == 0u && TexelY == 0u)
				{
					switch (Result.HitType)
					{
					case EScreenProbeHitType::Screen: ++ScreenHits; break;
					case EScreenProbeHitType::Card:   ++CardHits;   break;
					case EScreenProbeHitType::Sky:    ++SkyHits;    break;
					default:                          ++Misses;     break;
					}
				}
			}
		}
	}
	State.ScreenHitCount = ScreenHits;
	State.CardHitCount   = CardHits;
	State.SkyHitCount    = SkyHits;
	State.MissCount      = Misses;

	// The filter's geometry guide must be the CURRENT frame's probes, not the history's.
	State.Probes = CurrentProbes;

	// ── The bilateral spatial filter (depth / normal weighted, so no wall leaks) ─────────────────
	std::vector<FVec3> Filtered(Raw.size(), FVec3{});
	for (std::uint32_t Probe = 0; Probe < ProbeCount; ++Probe)
	{
		for (std::uint32_t TexelY = 0; TexelY < Edge; ++TexelY)
		{
			for (std::uint32_t TexelX = 0; TexelX < Edge; ++TexelX)
			{
				Filtered[static_cast<std::size_t>(Probe) * Edge * Edge
					+ OctahedronTexelIndex(TexelX, TexelY, Edge)] =
					ScreenProbeFilterTexel(std::span<const FVec3>(Raw), State, Config, Probe, TexelX, TexelY);
			}
		}
	}

	// ── The temporal accumulation (PrevViewProj reprojection + 45 degree / depth rejection) ───────
	std::vector<float> Frames(ProbeCount, 0.0f);
	for (std::uint32_t Probe = 0; Probe < ProbeCount; ++Probe)
	{
		const FScreenProbeSample& Sample = State.Probes[Probe];
		const bool bHistoryUsable = Config.bEnableTemporalAccumulation && State.bHistoryValid
			&& State.HistoryRadiance.size() == State.Radiance.size()
			&& State.HistoryProbes.size() == State.Probes.size();
		float Alpha = 1.0f;
		float FramesAccumulated = 1.0f;
		if (bHistoryUsable && Sample.bValid)
		{
			const FScreenProbeReprojection Reprojection = ReprojectScreenProbe(Config, Desc, State, Sample);
			if (Reprojection.bValid)
			{
				const std::uint32_t HistoryProbe = Reprojection.ProbeY * ProbesX + Reprojection.ProbeX;
				const float PreviousFrames = (HistoryProbe < State.NumFramesAccumulated.size())
					? State.NumFramesAccumulated[HistoryProbe] : 0.0f;
				const float Ceiling = static_cast<float>((std::max)(1u, Config.MaxFramesAccumulated));
				FramesAccumulated = (std::min)(PreviousFrames + 1.0f, Ceiling);
				Alpha = 1.0f / (FramesAccumulated + 0.0f);
			}
		}
		Frames[Probe] = FramesAccumulated;

		for (std::uint32_t TexelY = 0; TexelY < Edge; ++TexelY)
		{
			for (std::uint32_t TexelX = 0; TexelX < Edge; ++TexelX)
			{
				const std::uint32_t Texel = OctahedronTexelIndex(TexelX, TexelY, Edge);
				const std::size_t Index = static_cast<std::size_t>(Probe) * Edge * Edge + Texel;
				FVec3 Value = Filtered[Index];
				if (Alpha < 1.0f && bHistoryUsable)
				{
					const FScreenProbeReprojection Reprojection =
						ReprojectScreenProbe(Config, Desc, State, Sample);
					const std::uint32_t HistoryProbe = (Reprojection.bValid && Reprojection.ProbeY < ProbesY
						&& Reprojection.ProbeX < ProbesX)
						? (Reprojection.ProbeY * ProbesX + Reprojection.ProbeX) : KSurfaceCacheInvalidIndex;
					if (HistoryProbe != KSurfaceCacheInvalidIndex)
					{
						const std::size_t HistoryIndex =
							static_cast<std::size_t>(HistoryProbe) * Edge * Edge + Texel;
						if (HistoryIndex < State.HistoryRadiance.size())
						{
							Value = State.HistoryRadiance[HistoryIndex] * (1.0f - Alpha) + Value * Alpha;
						}
					}
				}
				State.Radiance[Index] = Value;
			}
		}
	}
	State.NumFramesAccumulated = Frames;

	// The published frame becomes the next frame's history (`bHistoryValid` is the "there was a frame
	// before this one" flag, which is what makes the first frame use `alpha == 1` instead of a blend).
	State.HistoryRadiance = State.Radiance;
	State.HistoryProbes   = State.Probes;
	State.bHistoryValid   = true;
	return true;
}

/// @brief Samples one probe atlas texel for a world direction (the reflection fallback's tap).
///
/// @param BlurRadius Half-edge of the box filter applied around the tap, in octahedral texels. A ROUGH
///        pixel's lobe covers most of a hemisphere, so a single point texel is both directionally wrong
///        AND noisy (adjacent pixels land on different texels because the GGX jitter moves them). The box
///        is UE's `NumTexels = sqrt(1 - cos) * ProbeResolution` cone-mip rule in its cheapest form, and it
///        is what makes "a rough surface's reflection is smooth" true rather than approximate.
[[nodiscard]] inline FVec3 SampleScreenProbeRadiance(const FScreenProbeGatherState& State,
	std::uint32_t ProbeX, std::uint32_t ProbeY, const FVec3& Direction,
	std::uint32_t BlurRadius = 0u) noexcept
{
	const std::uint32_t Edge = (std::max)(1u, State.OctahedronResolution);
	if (State.ProbesX == 0u || State.ProbesY == 0u || State.Radiance.empty())
	{
		return FVec3{ 0.0f, 0.0f, 0.0f };
	}
	const std::uint32_t ClampedX = (std::min)(ProbeX, State.ProbesX - 1u);
	const std::uint32_t ClampedY = (std::min)(ProbeY, State.ProbesY - 1u);
	const std::uint32_t Probe = ClampedY * State.ProbesX + ClampedX;
	const FVec2 Texel = OctahedronDirectionToTexel(Direction, Edge);
	const std::int32_t Last = static_cast<std::int32_t>(Edge) - 1;
	const std::int32_t CenterX = (std::max)(0, (std::min)(
		static_cast<std::int32_t>((std::max)(0.0f, Texel.X)), Last));
	const std::int32_t CenterY = (std::max)(0, (std::min)(
		static_cast<std::int32_t>((std::max)(0.0f, Texel.Y)), Last));
	const std::int32_t Radius = static_cast<std::int32_t>((std::min)(BlurRadius, 4u));
	if (Radius <= 0)
	{
		const std::uint32_t Index = State.GetRadianceTexelIndex(Probe,
			static_cast<std::uint32_t>(CenterX), static_cast<std::uint32_t>(CenterY));
		return (Index < State.Radiance.size()) ? State.Radiance[Index] : FVec3{ 0.0f, 0.0f, 0.0f };
	}
	FVec3 Accumulator{ 0.0f, 0.0f, 0.0f };
	float Count = 0.0f;
	for (std::int32_t OffsetY = -Radius; OffsetY <= Radius; ++OffsetY)
	{
		for (std::int32_t OffsetX = -Radius; OffsetX <= Radius; ++OffsetX)
		{
			const std::int32_t X = (std::max)(0, (std::min)(CenterX + OffsetX, Last));
			const std::int32_t Y = (std::max)(0, (std::min)(CenterY + OffsetY, Last));
			Accumulator += State.Radiance[State.GetRadianceTexelIndex(Probe,
				static_cast<std::uint32_t>(X), static_cast<std::uint32_t>(Y))];
			Count += 1.0f;
		}
	}
	return (Count > 0.0f) ? (Accumulator / Count) : FVec3{ 0.0f, 0.0f, 0.0f };
}

/// @brief Every tuning knob of the roughness-adaptive hybrid reflection (UE's defaults are the values).
struct FReflectionConfig
{
	/// @brief `r.Lumen.Reflections.MaxRoughnessToTrace` (`0.6`): past this a pixel is NOT traced.
	float         MaxRoughnessToTrace  = 0.6f;
	/// @brief `r.Lumen.Reflections.RoughnessFadeLength` (`0.1`): the fade band beyond the threshold.
	float         RoughnessFadeLength  = 0.1f;
	/// @brief `r.Lumen.Reflections.GGXSamplingBias` (`0.1`): the lobe clamping bias.
	float         GgxSamplingBias      = 0.1f;
	/// @brief The screen-space march's step count (`32`).
	std::uint32_t SsrMaxSteps          = 32;

	// ── Appended tuning (the W2B.1 contract's remaining knobs) ───────────────────────────────────

	/// @brief The tile edge used for the roughness classification (`KReflectionTileSize`).
	std::uint32_t TileSize             = KReflectionTileSize;
	/// @brief A tile whose average roughness is below this is `Smooth` (`trace every pixel`).
	float         TileSmoothThreshold  = 0.2f;
	/// @brief A tile whose average roughness is above this is `Rough` (`skip the trace`).
	float         TileRoughThreshold   = 0.5f;
	/// @brief The temporal denoiser's frame ceiling (`KReflectionMaxFramesAccumulated`).
	std::uint32_t MaxFramesAccumulated = KReflectionMaxFramesAccumulated;
	/// @brief How far one SSR ray reaches (world units).
	float         MaxTraceDistance     = 500.0f;
	/// @brief A depth-buffer surface counts as a hit when the ray is this many strides behind it.
	float         SsrThicknessScale    = 2.0f;
	/// @brief The SSR march's `t` growth factor (geometric: near steps stay small).
	float         SsrStrideScale       = 1.25f;
	/// @brief The bilateral spatial denoiser's kernel radius in pixels (`KernelRadius * sat(8 * rough)`).
	float         SpatialFilterKernelRadius = 8.0f;
	/// @brief Samples per pixel in the bilateral denoiser (a Hammersley disc, UE's `NumSamples`).
	std::uint32_t SpatialFilterNumSamples = 8u;
	/// @brief `SpatialFilterDepthWeightScale` (`exp2(-Scale * rel^2)`).
	float         SpatialFilterDepthWeightScale = 1000.0f;
	/// @brief The luminance weight's floor (`max(StdDev, this)`).
	float         SpatialFilterLuminanceFloor = 0.001f;
	bool          bEnableSpatialFilter = true;
	bool          bEnableTemporal      = true;

	/// @brief Clamps every field into its legal range.
	[[nodiscard]] FReflectionConfig GetSanitized() const noexcept
	{
		FReflectionConfig Out = *this;
		Out.MaxRoughnessToTrace = (std::max)(0.0f, (std::min)(Out.MaxRoughnessToTrace, 1.0f));
		Out.RoughnessFadeLength = (std::max)(1.0e-4f, (std::min)(Out.RoughnessFadeLength, 1.0f));
		Out.GgxSamplingBias = (std::max)(0.0f, (std::min)(Out.GgxSamplingBias, 1.0f));
		Out.SsrMaxSteps = (std::max)(1u, (std::min)(Out.SsrMaxSteps, 256u));
		Out.TileSize = (std::max)(1u, (std::min)(Out.TileSize, 64u));
		Out.TileSmoothThreshold = (std::max)(0.0f, (std::min)(Out.TileSmoothThreshold, 1.0f));
		Out.TileRoughThreshold =
			(std::max)(Out.TileSmoothThreshold, (std::min)(Out.TileRoughThreshold, 1.0f));
		Out.MaxFramesAccumulated = (std::max)(1u, (std::min)(Out.MaxFramesAccumulated, 64u));
		Out.MaxTraceDistance = (std::max)(0.1f, Out.MaxTraceDistance);
		Out.SsrThicknessScale = (std::max)(0.01f, (std::min)(Out.SsrThicknessScale, 32.0f));
		Out.SsrStrideScale = (std::max)(1.01f, (std::min)(Out.SsrStrideScale, 4.0f));
		Out.SpatialFilterKernelRadius = (std::max)(0.0f, (std::min)(Out.SpatialFilterKernelRadius, 64.0f));
		Out.SpatialFilterNumSamples = (std::max)(1u, (std::min)(Out.SpatialFilterNumSamples, 32u));
		Out.SpatialFilterDepthWeightScale = (std::max)(0.0f, Out.SpatialFilterDepthWeightScale);
		Out.SpatialFilterLuminanceFloor = (std::max)(1.0e-6f, Out.SpatialFilterLuminanceFloor);
		return Out;
	}
};

/// @brief `GetSpecularLobeHalfAngle`, ported 1:1 from UE 5.6 `LumenReflectionDenoiserCommon.ush:44-50`
///        ("Moving Frostbite to PBR 3.0", `E = 0.75`).
[[nodiscard]] inline float GetReflectionSpecularLobeHalfAngle(float Roughness) noexcept
{
	const float E = 0.75f;
	const float R = (std::max)(0.0f, Roughness);
	return std::atan((R * R * E) / (1.0f - E));
}

/// @brief The roughness fade: `1` while a pixel is traceable, `0` past the fade band, linear between.
///
/// This single number IS the "roughness-adaptive" half of the plan: at `1` the pixel takes the traced
/// screen reflection, at `0` it takes the smooth SurfaceCache / sky fallback, and the band in between is
/// what stops the two from popping.
[[nodiscard]] inline float ComputeReflectionTraceWeight(const FReflectionConfig& Config,
	float Roughness) noexcept
{
	const float Trace = Config.MaxRoughnessToTrace;
	const float Fade  = (std::max)(1.0e-4f, Config.RoughnessFadeLength);
	if (!(Roughness > Trace))
	{
		return 1.0f;
	}
	if (!(Roughness < Trace + Fade))
	{
		return 0.0f;
	}
	// Clamped on BOTH ends: `Trace + Fade` is not exactly representable in binary32, so the last band
	// value can land a few ULPs below 0 and would otherwise produce a tiny NEGATIVE traced weight.
	const float Ratio = (Roughness - Trace) / Fade;
	return (std::max)(0.0f, (std::min)(1.0f - Ratio, 1.0f));
}

/// @brief One `8 x 8` tile's roughness classification result.
struct FReflectionTile
{
	std::uint32_t X = 0;
	std::uint32_t Y = 0;
	std::uint32_t PixelCount   = 0;
	std::uint32_t SmoothPixels = 0; ///< pixels below `MaxRoughnessToTrace`
	std::uint32_t RoughPixels  = 0; ///< pixels past `MaxRoughnessToTrace + RoughnessFadeLength`
	float         MinRoughness     = 1.0f;
	float         MaxRoughness     = 0.0f;
	float         AverageRoughness = 0.0f;
	EReflectionTileType Type = EReflectionTileType::Mixed;
};

/// @brief Classifies a tile from its AVERAGE roughness (the `Smooth`/`Mixed`/`Rough` ladder).
[[nodiscard]] inline EReflectionTileType ClassifyReflectionTile(const FReflectionConfig& Config,
	float AverageRoughness) noexcept
{
	if (!(AverageRoughness > Config.TileSmoothThreshold))
	{
		return EReflectionTileType::Smooth;
	}
	if (AverageRoughness > Config.TileRoughThreshold)
	{
		return EReflectionTileType::Rough;
	}
	return EReflectionTileType::Mixed;
}

/// @brief Buckets the per-pixel roughness of a `Width x Height` view into `8 x 8` tiles (deterministic).
///
/// @return How many tiles were produced (`ceil(W / TileSize) * ceil(H / TileSize)`).
[[nodiscard]] inline std::uint32_t BuildReflectionTileGrid(const FReflectionConfig& InConfig,
	std::span<const float> Roughness, std::uint32_t Width, std::uint32_t Height,
	std::vector<FReflectionTile>& OutTiles)
{
	OutTiles.clear();
	const FReflectionConfig Config = InConfig.GetSanitized();
	if (Width == 0u || Height == 0u || Roughness.size() < static_cast<std::size_t>(Width) * Height)
	{
		return 0u;
	}
	const std::uint32_t TileSize = Config.TileSize;
	const std::uint32_t TilesX   = (Width + TileSize - 1u) / TileSize;
	const std::uint32_t TilesY   = (Height + TileSize - 1u) / TileSize;
	OutTiles.assign(static_cast<std::size_t>(TilesX) * TilesY, FReflectionTile{});

	for (std::uint32_t Y = 0; Y < Height; ++Y)
	{
		for (std::uint32_t X = 0; X < Width; ++X)
		{
			FReflectionTile& Tile = OutTiles[static_cast<std::size_t>(Y / TileSize) * TilesX + (X / TileSize)];
			const float Value = Roughness[static_cast<std::size_t>(Y) * Width + X];
			Tile.MinRoughness = (std::min)(Tile.MinRoughness, Value);
			Tile.MaxRoughness = (std::max)(Tile.MaxRoughness, Value);
			Tile.AverageRoughness += Value;
			++Tile.PixelCount;
			if (!(Value > Config.MaxRoughnessToTrace))
			{
				++Tile.SmoothPixels;
			}
			if (!(Value < Config.MaxRoughnessToTrace + Config.RoughnessFadeLength))
			{
				++Tile.RoughPixels;
			}
		}
	}
	for (std::uint32_t Y = 0; Y < TilesY; ++Y)
	{
		for (std::uint32_t X = 0; X < TilesX; ++X)
		{
			FReflectionTile& Tile = OutTiles[static_cast<std::size_t>(Y) * TilesX + X];
			Tile.X = X;
			Tile.Y = Y;
			if (Tile.PixelCount > 0u)
			{
				Tile.AverageRoughness /= static_cast<float>(Tile.PixelCount);
			}
			Tile.Type = ClassifyReflectionTile(Config, Tile.AverageRoughness);
		}
	}
	return static_cast<std::uint32_t>(OutTiles.size());
}

/// @brief One screen-space reflection ray's answer.
struct FReflectionTraceResult
{
	FVec3 Color{ 0.0f, 0.0f, 0.0f };
	float HitDistance = 0.0f;
	/// @brief `[0, 1]`: how much the trace may be trusted (step count, edge proximity, roughness).
	float Confidence = 0.0f;
	std::uint32_t StepCount = 0;
	EReflectionHitType HitType = EReflectionHitType::Miss;
};

/// @brief The GGX half-vector perturbation of a reflection direction (the `GgxSamplingBias` knob).
///
/// `Bias` clamps the lobe: `effRoughness = max(Roughness, Bias)` mixes the mirror direction with a
/// perturbed one, which is what keeps a roughness-0 pixel from producing a single aliased ray and what
/// UE's `GGXSamplingBias` does. Fully deterministic (`Xi` is the caller's `[0,1)^2` pair).
///
/// @param IncomingDirection The ray FROM the camera TOWARDS the surface (the direction the caller traced
///        the primary hit along). GGX is defined on the OUTGOING view vector, so the body negates it --
///        passing the outgoing vector instead flips the whole lobe below the surface, which is exactly
///        the sign bug that makes every rough reflection black.
[[nodiscard]] inline FVec3 SampleGgxReflectionDirection(const FVec3& Normal,
	const FVec3& IncomingDirection, float Roughness, float Bias, const FVec2& Xi) noexcept
{
	const FVec3 N = Normal.Normalized();
	const FVec3 V = -IncomingDirection.Normalized(); // surface -> eye (the outgoing view vector)
	// `reflect(-V, N) == -V + 2 (V . N) N`.
	const FVec3 Mirror = (V * -1.0f + N * (2.0f * V.Dot(N))).Normalized();
	if (!(Mirror.LengthSq() > 0.0f))
	{
		return N;
	}
	const float Alpha = (std::max)(1.0e-3f, (std::max)(Roughness, Bias) * (std::max)(Roughness, Bias));
	const float U1 = (std::max)(1.0e-4f, (std::min)(Xi.X, 0.9999f));
	const float U2 = (std::max)(0.0f, (std::min)(Xi.Y, 0.9999f));
	const float Phi = 6.283185307179586f * U1;
	const float CosTheta = std::sqrt((1.0f - U2) / (1.0f + (Alpha * Alpha - 1.0f) * U2));
	const float SinTheta = std::sqrt((std::max)(0.0f, 1.0f - CosTheta * CosTheta));
	const FVec3 Helper = (std::fabs(N.Z) < 0.9f) ? FVec3{ 0.0f, 0.0f, 1.0f } : FVec3{ 1.0f, 0.0f, 0.0f };
	const FVec3 Tangent = Helper.Cross(N).Normalized();
	const FVec3 Bitangent = N.Cross(Tangent);
	const FVec3 Half = (Tangent * (SinTheta * std::cos(Phi)) + Bitangent * (SinTheta * std::sin(Phi))
		+ N * CosTheta).Normalized();
	const FVec3 Perturbed = (Half * (2.0f * V.Dot(Half)) - V).Normalized();
	return (Perturbed.LengthSq() > 0.0f) ? Perturbed : Mirror;
}

/// @brief The SSR march for ONE pixel (`SsrMaxSteps` geometric steps against the linear depth buffer).
///
/// The confidence is `1 - steps/maxSteps` times the roughness trace weight, which is what makes a rough
/// pixel fall back to the probe radiance even when its march happened to hit something: a 32-step march
/// on a rough surface is noise, not information.
[[nodiscard]] inline FReflectionTraceResult TraceScreenSpaceReflection(const FReflectionConfig& Config,
	const FScreenProbeGatherDesc& Desc, const FVec3& WorldPosition, const FVec3& Direction,
	float Roughness) noexcept
{
	FReflectionTraceResult Result;
	const std::uint32_t Width  = (std::max)(Desc.ViewportWidth, 1u);
	const std::uint32_t Height = (std::max)(Desc.ViewportHeight, 1u);
	if (Desc.CpuSceneDepth.size() != static_cast<std::size_t>(Width) * Height)
	{
		return Result;
	}
	const std::uint32_t Steps = (std::max)(1u, Config.SsrMaxSteps);
	const float StrideScale = (std::max)(1.01f, Config.SsrStrideScale);
	const float MaxDistance = (std::max)(0.1f, Config.MaxTraceDistance);

	float Travel = (std::max)(0.05f, 0.02f);
	float Stride = 0.05f;
	// The same CROSSING rule the probe ladder uses: a reflection ray leaves the surface, so it may only
	// count a hit once it was in FRONT of the surface on the previous step. Without it every grazing ray
	// reports a hit against the very surface it started from, which turns the SSR into a mirror of itself.
	bool bPreviousInFront = false;
	for (std::uint32_t Step = 0; Step < Steps; ++Step)
	{
		++Result.StepCount;
		if (!(Travel < MaxDistance))
		{
			break;
		}
		const FVec3 Sample = WorldPosition + Direction * Travel;
		FVec2 Uv{};
		float RayDepth = 0.0f;
		if (!ScreenProbeWorldToUv(Desc, Sample, Uv, RayDepth))
		{
			break;
		}
		if (Uv.X < 0.0f || Uv.Y < 0.0f || Uv.X >= 1.0f || Uv.Y >= 1.0f)
		{
			break;
		}
		const std::uint32_t PixelX = (std::min)(static_cast<std::uint32_t>(Uv.X * static_cast<float>(Width)),
			Width - 1u);
		const std::uint32_t PixelY = (std::min)(static_cast<std::uint32_t>(Uv.Y * static_cast<float>(Height)),
			Height - 1u);
		const std::size_t Index = static_cast<std::size_t>(PixelY) * Width + PixelX;
		const float SurfaceDepth = Desc.CpuSceneDepth[Index];
		const float Thickness = (std::max)(0.02f, Stride * Config.SsrThicknessScale);
		const bool bBehind = (SurfaceDepth > 0.0f) && (RayDepth > SurfaceDepth + Thickness);
		if (bBehind && bPreviousInFront)
		{
			Result.Color = (Index < Desc.CpuSceneRadiance.size()) ? Desc.CpuSceneRadiance[Index]
																: FVec3{ 0.0f, 0.0f, 0.0f };
			Result.HitDistance = Travel;
			Result.HitType = EReflectionHitType::Screen;
			const float StepFade = 1.0f - static_cast<float>(Step) / static_cast<float>(Steps);
			Result.Confidence = (std::max)(0.0f, (std::min)(StepFade * ComputeReflectionTraceWeight(Config,
				Roughness), 1.0f));
			return Result;
		}
		bPreviousInFront = !bBehind;
		Travel += Stride;
		Stride *= StrideScale;
	}
	return Result;
}

/// @brief The CPU mirror of the GPU reflection chain: colour, hit distance, confidence and history.
struct FHybridReflectionState
{
	std::uint32_t Width  = 0;
	std::uint32_t Height = 0;
	std::vector<FVec3> Color;
	std::vector<FVec3> RawColor;
	std::vector<float> HitDistance;
	std::vector<float> Confidence;
	std::vector<FVec3> HistoryColor;
	std::vector<float> FramesAccumulated;
	std::vector<FReflectionTile> Tiles;
	std::uint32_t TileCountX = 0;
	std::uint32_t TileCountY = 0;
	std::uint64_t FrameIndex = 0;
	bool bHistoryValid = false;
	/// @brief How many pixels the SSR answered this frame (the ladder's observables).
	std::uint32_t ScreenHitCount = 0;
	std::uint32_t CardHitCount   = 0;
	std::uint32_t SkyHitCount    = 0;

	void ResetHistory()
	{
		HistoryColor.clear();
		FramesAccumulated.assign(Color.size(), 0.0f);
		bHistoryValid = false;
	}
};

/// @brief One frame's hybrid-reflection inputs. `Cpu*` members feed the CPU reference only.
struct FHybridReflectionDesc
{
	/// @brief GPU inputs (ignored by the CPU path).
	FRHITextureHandle DepthTexture{};
	FRHITextureHandle NormalRoughnessTexture{};
	FRHITextureHandle SceneColorTexture{};
	FRHITextureHandle ScreenProbeRadianceTexture{};

	FMat4 ViewProj{};
	FMat4 PrevViewProj{};
	FVec3 CameraWorldPosition{};
	FVec3 CameraForward{ 0.0f, 0.0f, -1.0f };
	FVec3 CameraRight{ 1.0f, 0.0f, 0.0f };
	FVec3 CameraUp{ 0.0f, 1.0f, 0.0f };
	float TanHalfFovY = 1.0f;
	float Aspect      = 1.0f;
	float NearPlane   = 0.1f;
	float FarPlane    = 1000.0f;

	FVec3 SunDirection{ 0.0f, 1.0f, 0.0f };
	FVec3 SunColorHdr{ 0.0f, 0.0f, 0.0f };
	FSkySh9 SkySh{};

	FRHIExtent2D ScreenExtent{};
	bool          bResetHistory = false;
	std::uint64_t FrameIndex    = 0;

	/// @brief CPU reference inputs (linear depth / world normal / roughness / HDR colour, W*H each).
	std::span<const float> CpuSceneDepth;
	std::span<const FVec3> CpuSceneNormal;
	std::span<const float> CpuSceneRoughness;
	std::span<const FVec3> CpuSceneRadiance;
	/// @brief CPU reference: the probe radiance the rough fallback reads (may be `nullptr`).
	const FScreenProbeGatherState* CpuScreenProbes = nullptr;

	/// @brief The camera desc the shared helpers take (so one struct serves both halves).
	[[nodiscard]] FScreenProbeGatherDesc GetCameraDesc() const noexcept
	{
		FScreenProbeGatherDesc Out;
		Out.ViewportWidth  = ScreenExtent.Width;
		Out.ViewportHeight = ScreenExtent.Height;
		Out.ViewProj       = ViewProj;
		Out.PrevViewProj   = PrevViewProj;
		Out.CameraWorldPosition = CameraWorldPosition;
		Out.CameraForward  = CameraForward;
		Out.CameraRight    = CameraRight;
		Out.CameraUp       = CameraUp;
		Out.TanHalfFovY    = TanHalfFovY;
		Out.Aspect         = Aspect;
		Out.NearPlane      = NearPlane;
		Out.FarPlane       = FarPlane;
		Out.SunDirection   = SunDirection;
		Out.SunColorHdr    = SunColorHdr;
		Out.SkySh          = SkySh;
		Out.bResetHistory  = bResetHistory;
		Out.FrameIndex     = FrameIndex;
		Out.CpuSceneDepth  = CpuSceneDepth;
		Out.CpuSceneRadiance = CpuSceneRadiance;
		return Out;
	}
};

/// @brief A BILINEAR tap of the probe atlas (`CalculateUpsampleInterpolationWeights`, UE's 2x2 probe bilerp).
///
/// A NEAREST tap makes the fallback blocky on the 16-pixel probe boundary: a visible grid, and -- worse for
/// this mechanism -- a high-frequency signal the temporal denoiser cannot remove, so the "a rough surface
/// reflects smoothly" claim would be false even though the maths behind it is right. The four-cell bilerp
/// is what makes the claim literally true, and it is the same arithmetic UE uses to upsample screen probes.
[[nodiscard]] inline FVec3 SampleScreenProbeRadianceBilinear(const FScreenProbeGatherState& State,
	const FScreenProbeGatherDesc& Camera, float DownsampleFactor, const FVec3& WorldPosition,
	const FVec3& Direction, std::uint32_t BlurRadius = 0u) noexcept
{
	if (State.ProbesX == 0u || State.ProbesY == 0u || State.Radiance.empty())
	{
		return FVec3{ 0.0f, 0.0f, 0.0f };
	}
	FVec2 Uv{};
	float Depth = 0.0f;
	if (!ScreenProbeWorldToUv(Camera, WorldPosition, Uv, Depth))
	{
		return FVec3{ 0.0f, 0.0f, 0.0f };
	}
	const float Stride = (std::max)(DownsampleFactor, 1.0f);
	const float Width  = static_cast<float>((std::max)(Camera.ViewportWidth, 1u));
	const float Height = static_cast<float>((std::max)(Camera.ViewportHeight, 1u));
	const float CoordX = (Uv.X * Width) / Stride - 0.5f;
	const float CoordY = (Uv.Y * Height) / Stride - 0.5f;
	const float BaseX  = std::floor(CoordX);
	const float BaseY  = std::floor(CoordY);
	const float FracX  = CoordX - BaseX;
	const float FracY  = CoordY - BaseY;

	FVec3 Accumulator{ 0.0f, 0.0f, 0.0f };
	float WeightSum = 0.0f;
	for (int OffsetY = 0; OffsetY < 2; ++OffsetY)
	{
		for (int OffsetX = 0; OffsetX < 2; ++OffsetX)
		{
			const int ProbeX = static_cast<int>(BaseX) + OffsetX;
			const int ProbeY = static_cast<int>(BaseY) + OffsetY;
			if (ProbeX < 0 || ProbeY < 0 || ProbeX >= static_cast<int>(State.ProbesX)
				|| ProbeY >= static_cast<int>(State.ProbesY))
			{
				continue;
			}
			const float Weight = ((OffsetX != 0) ? FracX : (1.0f - FracX))
				* ((OffsetY != 0) ? FracY : (1.0f - FracY));
			if (!(Weight > 0.0f))
			{
				continue;
			}
			Accumulator += SampleScreenProbeRadiance(State, static_cast<std::uint32_t>(ProbeX),
				static_cast<std::uint32_t>(ProbeY), Direction, BlurRadius) * Weight;
			WeightSum += Weight;
		}
	}
	if (!(WeightSum > 1.0e-6f))
	{
		return SampleScreenProbeRadiance(State, 0u, 0u, Direction, BlurRadius);
	}
	return Accumulator / WeightSum;
}

/// @brief The smooth fallback a pixel takes when its roughness pushes it out of the trace band.
///
/// This is the `SurfaceCache / L2 sky SH` rung of the reflection ladder: it samples the screen probe's
/// octahedral radiance at the pixel's own tile (the cheapest "what does the surface cache say this point
/// sees" tap) and blends the L2 sky radiance in by `(1 - skyVisibility)`. It is smooth BY CONSTRUCTION --
/// a box of 64 directions averaged through the probe -- which is exactly the property the acceptance
/// suite grades ("a rough surface's reflection must not be noisier than its fallback").
[[nodiscard]] inline FVec3 SampleReflectionFallback(const FReflectionConfig& InConfig,
	const FHybridReflectionDesc& Desc, const FScreenProbeGatherDesc& Camera, const FVec3& WorldPosition,
	const FVec3& Normal, const FVec3& ReflectionDirection, float Roughness) noexcept
{
	const FReflectionConfig Config = InConfig.GetSanitized();
	FVec3 Result{ 0.0f, 0.0f, 0.0f };
	float WeightSum = 0.0f;
	if (Desc.CpuScreenProbes != nullptr && !Desc.CpuScreenProbes->Radiance.empty())
	{
		// The lobe's width decides the box: a mirror pixel taps one texel, a fully rough one averages the
		// whole 7x7 neighbourhood (`BlurRadius = round(4 * roughness)`), which is what removes the
		// octahedral-texel noise a point tap would otherwise inject into the fallback.
		const std::uint32_t BlurRadius = static_cast<std::uint32_t>(
			(std::min)(4.0f, (std::max)(0.0f, 4.0f * Roughness)) + 0.5f);
		Result += SampleScreenProbeRadianceBilinear(*Desc.CpuScreenProbes, Camera, 16.0f, WorldPosition,
			ReflectionDirection, BlurRadius);
		WeightSum += 1.0f;
	}
	if (Config.MaxRoughnessToTrace > 0.0f || WeightSum <= 0.0f)
	{
		// The sky term is always present so a fully rough pixel is never black: `EvaluateSkyShRadiance`
		// in the mirrored direction plus the cosine-weighted ambient along the normal.
		Result += EvaluateSkyShRadiance(Desc.SkySh, ReflectionDirection) * 0.5f;
		Result += EvaluateSkyShIrradiance(Desc.SkySh, Normal) * 0.5f;
		WeightSum += 1.0f;
	}
	if (!(WeightSum > 0.0f))
	{
		return FVec3{ 0.0f, 0.0f, 0.0f };
	}
	return Result / WeightSum;
}

/// @brief The deterministic `[0, 1)^2` sample pair of a pixel (`Hammersley16`, UE 5.6 `MonteCarlo.ush`).
[[nodiscard]] inline FVec2 ReflectionHammersleySample(std::uint32_t Index, std::uint32_t Count,
	std::uint32_t Frame) noexcept
{
	const float Denom = static_cast<float>((std::max)(Count, 1u));
	const float E1 = static_cast<float>(Index) / Denom;
	// The bit-reversed radical inverse of `Index`, masked to 16 bits (`reversebits(Index) >> 16`).
	std::uint32_t Reversed = 0u;
	for (std::uint32_t Bit = 0; Bit < 16u; ++Bit)
	{
		Reversed = (Reversed << 1u) | ((Index >> Bit) & 1u);
	}
	const float E2 = static_cast<float>((Reversed ^ (Frame * 2654435761u)) & 0xFFFFu) / 65536.0f;
	return FVec2{ E1, E2 };
}

/// @brief The bilateral spatial denoiser for ONE pixel (`LumenReflectionDenoiserSpatial.usf:80-135`).
///
/// `KernelRadius = SpatialFilterKernelRadius * saturate(8 * roughness)` (UE's own roughness ramp), the
/// depth weight is `exp2(-Scale * rel^2)` against the CENTER PIXEL'S PLANE (not against its depth alone,
/// which is what makes a grazing plane filter correctly), and the normal weight is UE's
/// `1 - saturate(angle / (LobeHalfAngle + 0.01))`.
[[nodiscard]] inline FVec3 FilterReflectionTexel(const FReflectionConfig& InConfig,
	const FHybridReflectionDesc& Desc, std::span<const FVec3> Colors, std::span<const float> Roughness,
	std::uint32_t PixelX, std::uint32_t PixelY) noexcept
{
	const FReflectionConfig Config = InConfig.GetSanitized();
	const std::uint32_t Width  = Desc.ScreenExtent.Width;
	const std::uint32_t Height = Desc.ScreenExtent.Height;
	if (Width == 0u || Height == 0u || Colors.size() < static_cast<std::size_t>(Width) * Height
		|| Roughness.size() < static_cast<std::size_t>(Width) * Height
		|| Desc.CpuSceneDepth.size() < static_cast<std::size_t>(Width) * Height
		|| Desc.CpuSceneNormal.size() < static_cast<std::size_t>(Width) * Height)
	{
		const std::size_t Index = static_cast<std::size_t>(PixelY) * Width + PixelX;
		return (Index < Colors.size()) ? Colors[Index] : FVec3{ 0.0f, 0.0f, 0.0f };
	}
	const std::size_t CenterIndex = static_cast<std::size_t>(PixelY) * Width + PixelX;
	const float CenterRoughness = Roughness[CenterIndex];
	const float KernelRadius = Config.SpatialFilterKernelRadius
		* (std::max)(0.0f, (std::min)(CenterRoughness * 8.0f, 1.0f));
	if (!Config.bEnableSpatialFilter || KernelRadius <= 1.0f)
	{
		return Colors[CenterIndex];
	}
	const FVec3 CenterNormal = Desc.CpuSceneNormal[CenterIndex];
	FVec3 CenterPosition = Desc.CameraWorldPosition;
	(void)ScreenProbePixelWorldPosition(Desc.GetCameraDesc(), static_cast<float>(PixelX),
		static_cast<float>(PixelY), Desc.CpuSceneDepth[CenterIndex], CenterPosition);
	const float PlaneOffset = CenterPosition.Dot(CenterNormal);
	const float LobeHalfAngle = GetReflectionSpecularLobeHalfAngle(CenterRoughness);
	const std::uint32_t Samples = (std::max)(1u, Config.SpatialFilterNumSamples);

	FVec3 Accumulator = Colors[CenterIndex];
	float WeightSum = 1.0f;
	for (std::uint32_t Sample = 0; Sample < Samples; ++Sample)
	{
		// A concentric disc sample (UE's `UniformSampleDiskConcentric`), rotated per pixel by the
		// Hammersley base, so two neighbours never share the same tap set.
		const FVec2 Xi = ReflectionHammersleySample(Sample, Samples, static_cast<std::uint32_t>(PixelY));
		const float Radius = std::sqrt(Xi.X) * KernelRadius;
		const float Angle  = 6.283185307179586f * Xi.Y;
		const float OffsetX = Radius * std::cos(Angle);
		const float OffsetY = Radius * std::sin(Angle);
		const float NeighborX = static_cast<float>(PixelX) + OffsetX;
		const float NeighborY = static_cast<float>(PixelY) + OffsetY;
		if (NeighborX < 0.0f || NeighborY < 0.0f || NeighborX >= static_cast<float>(Width)
			|| NeighborY >= static_cast<float>(Height))
		{
			continue;
		}
		const std::uint32_t NX = static_cast<std::uint32_t>(NeighborX);
		const std::uint32_t NY = static_cast<std::uint32_t>(NeighborY);
		const std::size_t NeighborIndex = static_cast<std::size_t>(NY) * Width + NX;
		const float NeighborDepth = Desc.CpuSceneDepth[NeighborIndex];
		if (!(NeighborDepth > 0.0f))
		{
			continue;
		}
		FVec3 NeighborPosition = Desc.CameraWorldPosition;
		(void)ScreenProbePixelWorldPosition(Desc.GetCameraDesc(), NeighborX, NeighborY, NeighborDepth,
			NeighborPosition);
		const float PlaneDistance = std::fabs(NeighborPosition.Dot(CenterNormal) - PlaneOffset);
		const float RelativeDepth = PlaneDistance / (std::max)(Desc.CpuSceneDepth[CenterIndex], 1.0e-4f);
		const float DepthWeight = std::exp2(-Config.SpatialFilterDepthWeightScale
			* RelativeDepth * RelativeDepth);
		const float Cosine = (std::max)(-1.0f,
			(std::min)(CenterNormal.Dot(Desc.CpuSceneNormal[NeighborIndex]), 1.0f));
		const float NormalAngle = std::acos(Cosine);
		const float NormalWeight = 1.0f - (std::max)(0.0f,
			(std::min)(NormalAngle / (LobeHalfAngle + 0.01f), 1.0f));
		const float Weight = DepthWeight * NormalWeight;
		if (!(Weight > 0.0f))
		{
			continue;
		}
		Accumulator += Colors[NeighborIndex] * Weight;
		WeightSum += Weight;
	}
	if (!(WeightSum > 1.0e-8f))
	{
		return Colors[CenterIndex];
	}
	return Accumulator / WeightSum;
}

/// @brief The full CPU hybrid-reflection chain: tiles -> SSR + fallback -> bilateral -> temporal.
///
/// In place on `State` (the previous frame is its history). The result is `State.Color`, the hit distance
/// and the confidence, plus the per-tile classification in `State.Tiles`.
[[nodiscard]] inline bool RunHybridReflectionsCpu(const FReflectionConfig& InConfig,
	const FHybridReflectionDesc& Desc, FHybridReflectionState& State)
{
	const FReflectionConfig Config = InConfig.GetSanitized();
	const std::uint32_t Width  = Desc.ScreenExtent.Width;
	const std::uint32_t Height = Desc.ScreenExtent.Height;
	if (Width == 0u || Height == 0u
		|| Desc.CpuSceneDepth.size() < static_cast<std::size_t>(Width) * Height
		|| Desc.CpuSceneRoughness.size() < static_cast<std::size_t>(Width) * Height)
	{
		return false;
	}
	const std::size_t PixelCount = static_cast<std::size_t>(Width) * Height;
	const bool bShapeChanged = (State.Width != Width) || (State.Height != Height);
	if (bShapeChanged || Desc.bResetHistory)
	{
		State.Width  = Width;
		State.Height = Height;
		State.Color.assign(PixelCount, FVec3{});
		State.RawColor.assign(PixelCount, FVec3{});
		State.HitDistance.assign(PixelCount, 0.0f);
		State.Confidence.assign(PixelCount, 0.0f);
		State.HistoryColor.clear();
		State.FramesAccumulated.assign(PixelCount, 0.0f);
		State.bHistoryValid = false;
	}
	State.FrameIndex = Desc.FrameIndex;

	// ── The `8 x 8` tile classification (skips whole tiles on a fully rough surface) ──────────────
	State.TileCountX = (Width + Config.TileSize - 1u) / Config.TileSize;
	State.TileCountY = (Height + Config.TileSize - 1u) / Config.TileSize;
	(void)BuildReflectionTileGrid(Config, Desc.CpuSceneRoughness, Width, Height, State.Tiles);

	const FScreenProbeGatherDesc Camera = Desc.GetCameraDesc();
	const FVec3 ViewDirection = Camera.CameraForward;
	std::uint32_t ScreenHits = 0u;
	std::uint32_t CardHits   = 0u;
	std::uint32_t SkyHits    = 0u;

	for (std::uint32_t Y = 0; Y < Height; ++Y)
	{
		for (std::uint32_t X = 0; X < Width; ++X)
		{
			const std::size_t Index = static_cast<std::size_t>(Y) * Width + X;
			const float Depth = Desc.CpuSceneDepth[Index];
			if (!(Depth > 0.0f))
			{
				// No surface: the reflection is the sky radiance in the view direction (never a hole).
				State.RawColor[Index] = EvaluateSkyShRadiance(Desc.SkySh, ViewDirection);
				State.HitDistance[Index] = 0.0f;
				State.Confidence[Index]  = 0.0f;
				++SkyHits;
				continue;
			}
			const FVec3 Normal = (Index < Desc.CpuSceneNormal.size())
				? Desc.CpuSceneNormal[Index] : FVec3{ 0.0f, 1.0f, 0.0f };
			const float Roughness = Desc.CpuSceneRoughness[Index];
			FVec3 WorldPosition = Desc.CameraWorldPosition;
			(void)ScreenProbePixelWorldPosition(Camera, static_cast<float>(X), static_cast<float>(Y),
				Depth, WorldPosition);
			const FVec3 ViewToSurface = (WorldPosition - Desc.CameraWorldPosition).Normalized();
			// The SSR jitter is a FIXED per-pixel sequence (no frame term) on purpose: a frame-varying
			// jitter has no temporal fixed point, so "a static scene converges" would be unprovable.
			const FVec2 Xi = ReflectionHammersleySample(X + Y * Width, Config.SsrMaxSteps, 0u);
			const FVec3 ReflectionDirection = SampleGgxReflectionDirection(Normal, ViewToSurface, Roughness,
				Config.GgxSamplingBias, Xi);

			const float TraceWeight = ComputeReflectionTraceWeight(Config, Roughness);
			FReflectionTraceResult Trace;
			if (TraceWeight > 0.0f)
			{
				Trace = TraceScreenSpaceReflection(Config, Camera, WorldPosition + Normal * 0.01f,
					ReflectionDirection, Roughness);
			}
			const FVec3 Fallback = SampleReflectionFallback(Config, Desc, Camera, WorldPosition, Normal,
				ReflectionDirection, Roughness);

			if (Trace.HitType == EReflectionHitType::Screen && Trace.Confidence > 0.0f)
			{
				const float TracedWeight = TraceWeight * Trace.Confidence;
				State.RawColor[Index] = Trace.Color * TracedWeight + Fallback * (1.0f - TracedWeight);
				State.HitDistance[Index] = Trace.HitDistance;
				State.Confidence[Index]  = TracedWeight;
				++ScreenHits;
			}
			else
			{
				State.RawColor[Index] = Fallback;
				State.HitDistance[Index] = 0.0f;
				State.Confidence[Index]  = 0.0f;
				if (Desc.CpuScreenProbes != nullptr && !Desc.CpuScreenProbes->Radiance.empty())
				{
					++CardHits;
				}
				else
				{
					++SkyHits;
				}
			}
		}
	}
	State.ScreenHitCount = ScreenHits;
	State.CardHitCount   = CardHits;
	State.SkyHitCount    = SkyHits;

	// ── The bilateral spatial denoise (roughness-scaled kernel radius) ────────────────────────────
	std::vector<FVec3> Denoised(PixelCount, FVec3{});
	for (std::uint32_t Y = 0; Y < Height; ++Y)
	{
		for (std::uint32_t X = 0; X < Width; ++X)
		{
			const std::size_t Index = static_cast<std::size_t>(Y) * Width + X;
			Denoised[Index] = FilterReflectionTexel(Config, Desc, std::span<const FVec3>(State.RawColor),
				Desc.CpuSceneRoughness, X, Y);
		}
	}

	// ── The 4-frame temporal accumulation + the neighbourhood clamp (anti-ghost) ─────────────────
	const bool bHistoryUsable = Config.bEnableTemporal && State.bHistoryValid
		&& State.HistoryColor.size() == PixelCount;
	const float Ceiling = static_cast<float>((std::max)(1u, Config.MaxFramesAccumulated));
	for (std::uint32_t Y = 0; Y < Height; ++Y)
	{
		for (std::uint32_t X = 0; X < Width; ++X)
		{
			const std::size_t Index = static_cast<std::size_t>(Y) * Width + X;
			FVec3 Value = Denoised[Index];
			if (bHistoryUsable)
			{
				// The clamp box is the 3x3 neighbourhood of THIS frame's denoised colour, in luminance:
				// a history far outside it is a disocclusion and is dropped instead of smeared.
				float MinLuma = 3.0e38f;
				float MaxLuma = 0.0f;
				for (std::int32_t OffsetY = -1; OffsetY <= 1; ++OffsetY)
				{
					for (std::int32_t OffsetX = -1; OffsetX <= 1; ++OffsetX)
					{
						const std::int32_t SampleX = static_cast<std::int32_t>(X) + OffsetX;
						const std::int32_t SampleY = static_cast<std::int32_t>(Y) + OffsetY;
						if (SampleX < 0 || SampleY < 0 || SampleX >= static_cast<std::int32_t>(Width)
							|| SampleY >= static_cast<std::int32_t>(Height))
						{
							continue;
						}
						const FVec3& Tap = Denoised[static_cast<std::size_t>(SampleY) * Width
							+ static_cast<std::uint32_t>(SampleX)];
						const float Luma = 0.2126f * Tap.X + 0.7152f * Tap.Y + 0.0722f * Tap.Z;
						MinLuma = (std::min)(MinLuma, Luma);
						MaxLuma = (std::max)(MaxLuma, Luma);
					}
				}
				FVec3 History = State.HistoryColor[Index];
				const float HistoryLuma = 0.2126f * History.X + 0.7152f * History.Y + 0.0722f * History.Z;
				if (HistoryLuma < MinLuma || HistoryLuma > MaxLuma)
				{
					History = Value;
				}
				const float PreviousFrames = State.FramesAccumulated[Index];
				const float Frames = (std::min)(PreviousFrames + 1.0f, Ceiling);
				const float Alpha = 1.0f / Frames;
				Value = History * (1.0f - Alpha) + Value * Alpha;
				State.FramesAccumulated[Index] = Frames;
			}
			else
			{
				State.FramesAccumulated[Index] = 1.0f;
			}
			State.Color[Index] = Value;
		}
	}
	State.HistoryColor = State.Color;
	State.bHistoryValid = true;
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) The service
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The surface-cache service (implemented by the anonymous `SurfaceCache.dll` plugin).
///
/// Two halves, and the split is load-bearing:
///   - the CPU half (`BuildMeshCards` / `CaptureCardGBuffer` + the value types above) needs NO device,
///     so a cook / CLI process can pre-project every mesh card set it will ever need;
///   - the GPU half (`Initialize` / `RegisterObject` / `UploadCardGBuffer` / `RelightCards` /
///     `BakeSkyCubeAndSH`) needs an `IRHI`, and BOTH writers record their work into the CALLER's
///     command list — never a `WaitIdle`, never a `GetBlockingUploadCount()` increment.
class ISurfaceCacheService
{
public:
	virtual ~ISurfaceCacheService() = default;

	// ── CPU surface (works with no RHI installed at all) ──────────────────────────────────────

	/// @brief Projects a mesh (or its AABB) into up to six axis-aligned cards.
	///
	/// A closed box yields all six; an up-facing plane yields exactly ONE (`+Y`), because a direction
	/// with no facing triangle is dropped instead of being paid for as an empty card. Each card's
	/// resolution is chosen from its projected area (`16/32/64/128`, a power of two). Deterministic.
	[[nodiscard]] virtual bool BuildMeshCards(const FMeshCardBuildDesc& Desc,
		std::vector<FMeshCardDesc>& OutCards) = 0;

	/// @brief Rasterizes the mesh's facing triangles into one card's static G-Buffer (deterministic).
	[[nodiscard]] virtual bool CaptureCardGBuffer(const FMeshCardGBufferDesc& Desc,
		FMeshCardGBuffer& OutGBuffer) = 0;

	// ── GPU lifetime ─────────────────────────────────────────────────────────────────────────

	/// @brief Creates the four atlases, the card SSBO, the relight pipeline and the staging ring.
	[[nodiscard]] virtual bool Initialize(const FSurfaceCacheConfig& Config) = 0;

	/// @brief Idempotent teardown: destroys every atlas, cube and buffer this service owns.
	virtual void Shutdown() = 0;

	[[nodiscard]] virtual bool IsInitialized() const noexcept = 0;

	// ── Object registration + static G-Buffer capture ────────────────────────────────────────

	/// @brief Allocates one atlas rect per card and publishes the object (returns a stable id).
	[[nodiscard]] virtual bool RegisterObject(const FSurfaceCacheObjectDesc& Desc,
		FSurfaceCacheObject& OutObject) = 0;

	/// @brief Releases an object's atlas rects (the blocks coalesce immediately) and its id.
	[[nodiscard]] virtual bool UnregisterObject(std::uint32_t ObjectId) = 0;

	/// @brief Records ONE non-blocking static G-Buffer upload into the card's atlas rect.
	///
	/// The four copies (`Albedo` / `Normal` / `Depth` / the zero-clear of the card's HDR radiance rect)
	/// are `UploadBuffer` (a mapped memcpy, never counted) + `CopyBufferToTexture` into `List`, so the
	/// caller never sees a `WaitIdle` and `GetBlockingUploadCount()` never moves.
	[[nodiscard]] virtual bool UploadCardGBuffer(IRHI& RHI, const FSurfaceCacheObject& Object,
		std::uint32_t CardIndex, const FMeshCardGBuffer& GBuffer, IRHICommandList& List) = 0;

	/// @brief Uploads the whole object's captured cards in one call (cube = one card set, one loop).
	[[nodiscard]] virtual bool UploadObjectGBuffers(IRHI& RHI, const FSurfaceCacheObject& Object,
		std::span<const FMeshCardGBuffer> GBuffers, IRHICommandList& List) = 0;

	// ── Lighting + the time-sliced compute relight ───────────────────────────────────────────

	virtual void SetLightingParams(const FSurfaceCacheLightingParams& Params) = 0;
	[[nodiscard]] virtual FSurfaceCacheLightingParams GetLightingParams() const noexcept = 0;

	/// @brief Records the `SurfaceCache.Relight` compute pass into `List` and returns the cards covered.
	///
	/// The pass reads the three static atlases + the card SSBO and writes the HDR radiance atlas. It
	/// refreshes a ROTATING WINDOW of at most `MaxRelightCardsPerFrame` cards (or `MaxCards` when that is
	/// non-zero), which is what makes a scene with thousands of cards affordable: every card is refreshed
	/// every `ceil(N / budget)` frames and nothing is ever re-rendered.
	[[nodiscard]] virtual std::uint32_t RelightCards(IRHI& RHI, IRHICommandList& List,
		std::uint32_t MaxCards = 0) = 0;

	// ── Sky cube + L2 SH ─────────────────────────────────────────────────────────────────────

	/// @brief Bakes the analytic sky into a native `TextureCube` AND its 9-coefficient L2 ambient term.
	///
	/// The cube (six `BaseArrayLayer` copies, one per face, recorded into `List`) is the RADIANCE
	/// including the soft sun disk; the SH is the SUNLESS dome, because the sun is the analytic DIRECT
	/// term of the relight — folding a delta light into the ambient integral would double-count it.
	[[nodiscard]] virtual bool BakeSkyCubeAndSH(const FSurfaceCacheSkyDesc& Desc, IRHI& RHI,
		IRHICommandList& List, FSkySh9& OutSh) = 0;

	// ── GPU accessors ────────────────────────────────────────────────────────────────────────

	[[nodiscard]] virtual FRHITextureHandle GetAlbedoAtlas() const noexcept = 0;
	[[nodiscard]] virtual FRHITextureHandle GetNormalAtlas() const noexcept = 0;
	[[nodiscard]] virtual FRHITextureHandle GetDepthAtlas() const noexcept = 0;
	[[nodiscard]] virtual FRHITextureHandle GetRadianceAtlas() const noexcept = 0;
	[[nodiscard]] virtual FRHITextureHandle GetSkyCube() const noexcept = 0;
	/// @brief The card SSBO (`FSurfaceCacheCardGpu` records) a consumer kernel binds at slot 0.
	[[nodiscard]] virtual FRHIBufferHandle GetCardBuffer() const noexcept = 0;
	/// @brief The card records as the CPU mirror holds them (`GetStats().LiveCards` of them are valid).
	[[nodiscard]] virtual const std::vector<FSurfaceCacheCardGpu>& GetCardRecords() const noexcept = 0;

	[[nodiscard]] virtual FSurfaceCacheStats GetStats() const noexcept = 0;
	[[nodiscard]] virtual FSurfaceCacheConfig GetConfig() const noexcept = 0;
	[[nodiscard]] virtual FSkySh9 GetSkySh() const noexcept = 0;

	// ── Object transform (SC-01) ─────────────────────────────────────────────────────────────
	//
	// Appended at the END of the interface on purpose: inserting a virtual anywhere else would shift the
	// vtable slot of every method declared after it.

	/// @brief Re-publishes one object under a NEW object-to-world matrix without touching its cards.
	///
	/// This is the cheap half of SC-01: the static G-Buffer, the atlas rects and the buddy residency are
	/// all object-local and stay untouched, so moving / rotating / mirroring / non-uniformly scaling an
	/// object costs one 112-byte record rewrite per card and one card-table upload -- never a re-capture
	/// and never a re-render.
	///
	/// @return `false` (and NO mutation) when the cache is not initialized or `ObjectId` is unknown.
	[[nodiscard]] virtual bool UpdateObjectTransform(std::uint32_t ObjectId,
		const FMat4& LocalToWorld) = 0;

	// ── SC-02 / SC-03 / SC-06 / SC-08 (appended, never inserted) ──────────────────────────────

	/// @brief The mesh-cards SSBO (`FSurfaceCacheMeshCardsGpu` records) a consumer binds for `CardLookup`.
	[[nodiscard]] virtual FRHIBufferHandle GetMeshCardsBuffer() const noexcept = 0;

	/// @brief The per-object `CardLookup[6]` records as the CPU mirror holds them.
	[[nodiscard]] virtual const std::vector<FSurfaceCacheMeshCardsGpu>& GetMeshCardsRecords() const noexcept = 0;

	/// @brief The page table: one entry per live card, `bLive == false` for a free slot.
	[[nodiscard]] virtual const std::vector<FSurfaceCacheCardPage>& GetCardPageTable() const noexcept = 0;

	/// @brief SC-02: publishes a new viewer distance and COMMITS at most one frame's resize budget.
	///
	/// The distance feeds `ComputeCardDistanceResolution`; a card whose desired ResLevel differs from the
	/// allocated one becomes a PENDING resize with `ComputeCardAllocationPriority` as its sort key, and the
	/// cheapest `ResLevelChangeBudget` pending resizes are committed right here (so the caller never has to
	/// drive a second pass). A card is only MOVED when its new tile fits, and a demotion is free (the
	/// smaller tile is guaranteed to fit inside the old one).
	///
	/// @param ObjectId       The object to re-evaluate.
	/// @param ViewerDistance Camera distance to the object (world units, `<= 0` = keep the current rule).
	/// @return How many cards actually changed residency (0 = nothing moved, which is the steady state).
	[[nodiscard]] virtual std::uint32_t SetObjectViewerDistance(std::uint32_t ObjectId,
		float ViewerDistance) = 0;

	/// @brief SC-08: captures one card through the Material `SurfaceCacheCapture` pass, with a CPU fallback.
	///
	/// See `FSurfaceCacheMaterialPassCaptureDesc` for the exact GPU-vs-CPU decision. The result is a fully
	/// populated `FMeshCardGBuffer` in the cache's configured encoding; uploading it is still the caller's
	/// `UploadCardGBuffer` / `UploadObjectGBuffers` call, so the async-upload discipline is unchanged.
	/// @return `false` only when BOTH paths failed (a degenerate card, a malformed mesh, no atlas).
	[[nodiscard]] virtual bool CaptureObjectWithMaterialPass(const FSurfaceCacheMaterialPassCaptureDesc& Desc,
		IRHI& RHI, IRHICommandList& List, FMeshCardGBuffer& OutGBuffer) = 0;

	/// @brief The linear emissive atlas (`SqrtAlbedo` encoding only; `{}` otherwise).
	[[nodiscard]] virtual FRHITextureHandle GetEmissiveAtlas() const noexcept = 0;

	/// @brief The `R8_UNorm` opacity atlas (`SqrtAlbedo` encoding only; `{}` otherwise).
	[[nodiscard]] virtual FRHITextureHandle GetOpacityAtlas() const noexcept = 0;

	/// @brief SC-02/SC-08: the exact ResLevel the sampler should sample a card's tile at.
	///
	/// `ComputeCardConeMipLevel` is the GLSL `SurfaceCacheConeMipLevel` in CPU form and is what a caller
	/// compares against `GetCardPageTable()[slot].AllocatedResLevel`.
	[[nodiscard]] virtual float GetCardConeMipLevel(float ConeHalfAngleCosine,
		std::uint32_t Resolution) const noexcept = 0;

	// ── W3-2 / SC-07: card tiles, local lights, real shadow occlusion (appended, never inserted) ──

	/// @brief The CARD TILE SSBO (`FSurfaceCacheCardTileGpu`, 8 B each) a consumer / test can bind.
	[[nodiscard]] virtual FRHIBufferHandle GetCardTileBuffer() const noexcept = 0;

	/// @brief The tile list the LAST relight pass dispatched (the CPU mirror of the SSBO).
	[[nodiscard]] virtual const std::vector<FSurfaceCacheCardTileGpu>& GetCardTiles() const noexcept = 0;

	/// @brief How many tiles that list holds (`Stats.CardTileCount`).
	[[nodiscard]] virtual std::uint32_t GetCardTileCount() const noexcept = 0;

	/// @brief How many tiles ONE full refresh of every live card would need (the waste-free denominator).
	///
	/// `GetCardTileCount() * ceil(LiveCards / Budget)` versus this number is exactly the "no 64x empty
	/// dispatch" claim: a `16`-texel card costs FOUR tiles, so a scene of small cards dispatches `64x` less
	/// than the fixed `128/8` grid did.
	[[nodiscard]] virtual std::uint32_t GetCardTilesPerFullRefresh() const noexcept = 0;

	/// @brief The local-light SSBO (`FSurfaceCacheLightGpu`, 64 B each); slot 0 is the FIRST local light.
	[[nodiscard]] virtual FRHIBufferHandle GetLightBuffer() const noexcept = 0;

	/// @brief Publishes the local-light array (the Stage-3 Clustered Light Grid's entry point).
	///
	/// The SUN is NOT part of this array: it stays in `FSurfaceCacheLightingParams`, so every pre-W3-2 call
	/// site keeps working byte for byte. A light beyond `Config.MaxLocalLights` is refused (counted and
	/// warned, never silently dropped), and the array is copied, so the caller's storage may die at once.
	/// @return `false` when the service is not initialized or the array exceeds the configured capacity.
	[[nodiscard]] virtual bool SetLocalLights(std::span<const FSurfaceCacheLightGpu> Lights) = 0;

	[[nodiscard]] virtual const std::vector<FSurfaceCacheLightGpu>& GetLocalLights() const noexcept = 0;

	/// @brief SC-07: the shadow bias / trace tuning (see `FSurfaceCacheShadowParams`).
	virtual void SetShadowParams(const FSurfaceCacheShadowParams& Params) = 0;
	[[nodiscard]] virtual FSurfaceCacheShadowParams GetShadowParams() const noexcept = 0;

	/// @brief The shadow-mask SSBO (`Config.LightsPerTile` masks of 16 dwords per tile).
	[[nodiscard]] virtual FRHIBufferHandle GetShadowMaskBuffer() const noexcept = 0;

	/// @brief SC-10: the `NumFramesAccumulated` atlas (`R8_UNorm`, `N / 255` per texel).
	[[nodiscard]] virtual FRHITextureHandle GetAccumulatedFramesAtlas() const noexcept = 0;

	/// @brief SC-10: the `SecondMoment` atlas (`R16G16_SFloat`: `r = E[luma^2]`, `g = E[max(r,g,b)^2]`).
	[[nodiscard]] virtual FRHITextureHandle GetSecondMomentAtlas() const noexcept = 0;

	/// @brief SC-10: the radiance atlas as the PREVIOUS frame left it (the temporal + 1-bounce source).
	[[nodiscard]] virtual FRHITextureHandle GetRadianceHistoryAtlas() const noexcept = 0;

	/// @brief SC-10: the temporal accumulation tuning.
	virtual void SetHistoryParams(const FSurfaceCacheHistoryParams& Params) = 0;
	[[nodiscard]] virtual FSurfaceCacheHistoryParams GetHistoryParams() const noexcept = 0;

	/// @brief SC-10: the baked sky SH evaluated with the `CosThetaAO` cone (the CPU and GPU verification
	///        entry).
	///
	/// This is `EvaluateSkyShIrradianceAoCone(GetSkySh(), ...)` and it is the SAME function the relight
	/// shader runs (`SurfaceCacheEvaluateSkyShIrradianceAoCone`), which is what makes the SH wiring
	/// falsifiable: a test evaluates a known dome on the CPU and compares the radiance atlas against it.
	[[nodiscard]] virtual FVec3 EvaluateSkyShIrradianceAoCone(const FVec3& WorldNormal,
		float CosThetaAO) const noexcept = 0;

	/// @brief SC-10: the direction the sky SH is brightest at (`EvaluateSkyShMaximumDirection`).
	[[nodiscard]] virtual FVec3 GetSkyShMaximumDirection() const noexcept = 0;

	// ── W3-2 / SC-13: the feedback closed loop + the 16-bucket scheduler (appended) ──────────────

	/// @brief The feedback SSBO a consumer pass `atomicAdd`s hit counts into (`FSurfaceCacheFeedbackEntryGpu`).
	[[nodiscard]] virtual FRHIBufferHandle GetFeedbackBuffer() const noexcept = 0;

	/// @brief SC-13: submits one frame's feedback records (the host's non-blocking readback lands here).
	///
	/// The records are deduped by `(CardIndex, ResLevel, PageCoord)` through the shared Wave-1
	/// `Maho::TUniquePageList` (MurmurMix + linear probing + strongest-priority-wins), filtered by
	/// `Config.FeedbackMinPageHits`, and turned into `FSurfaceCacheRefreshRequest`s whose `DistanceBucket`
	/// is `ComputeCardDistanceBucket(distance)`. The next `RelightCards` / the frame feature truncates that
	/// list by the buckets instead of round-robining the whole card table.
	///
	/// @param Entries The records (`IsValid()` ones only are considered; the invalid ones are counted).
	/// @return How many refresh requests the submission produced (after dedupe + the hit filter).
	[[nodiscard]] virtual std::uint32_t SubmitSurfaceCacheFeedback(
		std::span<const FSurfaceCacheFeedbackEntryGpu> Entries) = 0;

	/// @brief SC-13: the refresh requests the last submission/scheduling pass produced.
	[[nodiscard]] virtual const std::vector<FSurfaceCacheRefreshRequest>& GetRefreshRequests() const noexcept = 0;

	/// @brief SC-13: runs the 16-bucket budget truncation over `GetRefreshRequests()` and reports it.
	///
	/// This is the CPU entry a test calls directly to assert the two acceptance properties:
	///   - every accepted request's bucket is `<= Stats.FeedbackLastBucket`;
	///   - a near request is never displaced by a far one for the same budget.
	///
	/// @param Budget         Slots to fill (`0` = `Config.MaxRelightCardsPerFrame`).
	/// @param OutAccepted    Receives the accepted request indices (`>= Budget` slots required).
	/// @return How many indices were written.
	[[nodiscard]] virtual std::uint32_t PlanRefreshFromDistanceBuckets(std::uint32_t Budget,
		std::span<std::uint32_t> OutAccepted) = 0;

	// ── W3-2 / SC-13: the OPTIONAL octahedral RadianceCache layer (appended) ─────────────────────

	/// @brief SC-13: turns the (previously dead) octahedral probe codec into a RadianceCache layer.
	///
	/// The grid is filled from the baked sky SH (`BakeSkyCubeAndSH`), so the layer is a real consumer of a
	/// real producer; a caller can re-fill it with its own radiance by writing the atlas through
	/// `GetRadianceCacheProbeAtlas()`. `false` (and no state change) on a degenerate grid.
	[[nodiscard]] virtual bool SetRadianceCacheProbes(const FRadianceCacheProbeGridDesc& Desc) = 0;

	[[nodiscard]] virtual const FRadianceCacheProbeGridDesc& GetRadianceCacheProbes() const noexcept = 0;

	/// @brief The CPU mirror of the probe atlas (`ProbeResolution^2` radiance texels per probe).
	[[nodiscard]] virtual std::span<const FVec3> GetRadianceCacheProbeAtlas() const noexcept = 0;

	/// @brief SC-13: one interpolated RadianceCache tap (parallax + cone mip + stochastic trilinear).
	///
	/// This is the CPU twin of the `KSurfaceCacheRadianceCacheGlsl` snippet's
	/// `SurfaceCacheSampleRadianceCacheInterpolated`, and it increments
	/// `Stats.RadianceCacheSamples` / `RadianceCacheMisses` so "the layer is exercised" is observable --
	/// which is why it is a stateful (non-`const`) entry point rather than a pure function.
	[[nodiscard]] virtual FRadianceCacheSample SampleRadianceCache(const FVec3& WorldPosition,
		const FVec3& WorldDirection, float ConeHalfAngleCosine, float RandomScalar,
		bool& bOutValid) = 0;

	/// @brief SC-07: publishes the OPTIONAL shadow map used when the SDF clipmap is unavailable.
	///
	/// @param ShadowMap    A single-channel image the shader samples through a world-to-shadow matrix.
	/// @param WorldToShadow The matrix that projects a world position into the map's `[0,1]` UV/depth.
	/// @return `false` (and no state change) for an invalid handle / a non-finite matrix.
	[[nodiscard]] virtual bool SetShadowMap(FRHITextureHandle ShadowMap,
		const FMat4& WorldToShadow) = 0;

	// ── WAVE 2B / W2B.1: Lumen Screen Probe Gather (SPG) (appended, never inserted) ───────────────
	//
	// APPENDED AT THE VERY END for the same reason every earlier block was: inserting a virtual anywhere
	// above would shift the vtable slot of every method declared after it, and the pre-W2B MeshCard /
	// relight / SH behaviour must keep working byte for byte against the SAME `.dll`.

	/// @brief Publishes the screen-probe tuning (clamped through `FScreenProbeGatherConfig::GetSanitized`).
	virtual void SetScreenProbeGatherConfig(const FScreenProbeGatherConfig& Config) = 0;

	[[nodiscard]] virtual FScreenProbeGatherConfig GetScreenProbeGatherConfig() const noexcept = 0;

	/// @brief Creates the four probe images, the history-geometry image and the two SPG pipelines.
	///
	/// The pass runs LATER than `Initialize` on purpose: a process that only wants the CPU card / relight
	/// half must not pay for a screen-probe atlas, exactly like the sky cube is created on first bake.
	/// @param ViewportWidth  The view's width in pixels (the probe grid is `ceil(W / 16)` wide).
	/// @param ViewportHeight The view's height in pixels.
	/// @return `false` when no device is initialized or the extents are degenerate.
	[[nodiscard]] virtual bool InitializeScreenProbes(std::uint32_t ViewportWidth,
		std::uint32_t ViewportHeight) = 0;

	/// @brief Records the SPG frame (a trace dispatch, a filter dispatch and the history blits).
	///
	/// The service owns every image layout on this path (exactly like `RecordPhysicalPageRaster`), so the
	/// caller only provides the frame's depth texture. The pass reads the depth as `R32_SFloat` holding the
	/// REVERSE-Z device Z `FMat4::Perspective` produces (`ScreenProbeLinearDepthToDeviceZ` is the bridge).
	/// @return `false` when the resources are not initialized / the depth handle is invalid.
	[[nodiscard]] virtual bool RecordScreenProbeGather(IRHI& RHI, IRHICommandList& List,
		const FScreenProbeGatherDesc& Desc) = 0;

	/// @brief Records the readback copy of the published probe radiance atlas into `Dst`.
	///
	/// `Dst` must have `ERHIBufferUsage::TransferDst`; its size must be at least
	/// `GetScreenProbeCount() * OctahedronResolution^2 * 4 * sizeof(float)` (the atlas is `RGBA32F`).
	[[nodiscard]] virtual bool RecordScreenProbeReadback(IRHI& RHI, IRHICommandList& List,
		FRHIBufferHandle Dst) = 0;

	/// @brief The published probe radiance atlas (`RGBA32F`, `ProbesX*8 x ProbesY*8`), or `{}`.
	[[nodiscard]] virtual FRHITextureHandle GetScreenProbeRadianceTexture() const noexcept = 0;

	/// @brief The probe count of the LAST GPU pass (`Stats.ScreenProbeCount`).
	[[nodiscard]] virtual std::uint32_t GetScreenProbeCount() const noexcept = 0;

	/// @brief The CPU mirror of the last CPU gather (empty until `RunScreenProbeGatherCPU` ran).
	[[nodiscard]] virtual const FScreenProbeGatherState& GetScreenProbeState() const noexcept = 0;

	/// @brief The CPU reference twin of `RecordScreenProbeGather` (no device, no RHI).
	///
	/// This is `RunScreenProbeGatherCpu` with the module's own state, so a cook / CLI process and the
	/// acceptance suite drive the SAME pipeline the GPU runs, and the two can be compared rung by rung.
	[[nodiscard]] virtual bool RunScreenProbeGatherCPU(const FScreenProbeGatherDesc& Desc) = 0;

	// ── WAVE 2B / W2B.1: roughness-adaptive hybrid reflections (appended, never inserted) ──────────

	/// @brief Publishes the reflection tuning (clamped through `FReflectionConfig::GetSanitized`).
	virtual void SetReflectionConfig(const FReflectionConfig& Config) = 0;
	[[nodiscard]] virtual FReflectionConfig GetReflectionConfig() const noexcept = 0;

	/// @brief Creates the four reflection images and the two reflection pipelines.
	[[nodiscard]] virtual bool InitializeHybridReflections(std::uint32_t ViewportWidth,
		std::uint32_t ViewportHeight) = 0;

	/// @brief Records the reflection frame (a trace dispatch, a temporal dispatch and the history blit).
	///
	/// `Desc.DepthTexture` / `NormalRoughnessTexture` / `SceneColorTexture` are SAMPLED by the trace, so
	/// the caller must leave them in `ShaderRead`; `ScreenProbeRadianceTexture` may be `{}` (the fallback
	/// then uses the sky SH alone, which is the documented "no probe layer" degrade).
	[[nodiscard]] virtual bool RecordHybridReflections(IRHI& RHI, IRHICommandList& List,
		const FHybridReflectionDesc& Desc) = 0;

	/// @brief Records the readback of the published reflection colour (`RGBA32F`, `W x H`) into `Dst`.
	[[nodiscard]] virtual bool RecordReflectionReadback(IRHI& RHI, IRHICommandList& List,
		FRHIBufferHandle Dst) = 0;

	/// @brief The published reflection colour texture (`RGBA32F`, the viewport extent), or `{}`.
	[[nodiscard]] virtual FRHITextureHandle GetReflectionColorTexture() const noexcept = 0;

	/// @brief The CPU mirror of the last CPU reflection pass (empty until `RunHybridReflectionsCPU` ran).
	[[nodiscard]] virtual const FHybridReflectionState& GetReflectionState() const noexcept = 0;

	/// @brief The CPU reference twin of `RecordHybridReflections` (no device, no RHI).
	[[nodiscard]] virtual bool RunHybridReflectionsCPU(const FHybridReflectionDesc& Desc) = 0;

	/// @brief Records the readback of the last pass's per-tile classification (`R32_UInt`, tile grid).
	///
	/// One `uint32` per tile: bits `0..1` = `EReflectionTileType`, bits `8..15` = the smooth pixel count
	/// (clamped to 255), bits `16..23` = the rough pixel count (clamped). It is what lets the acceptance
	/// suite assert the classification the GPU really produced instead of the one the CPU predicted.
	[[nodiscard]] virtual bool RecordReflectionTileReadback(IRHI& RHI, IRHICommandList& List,
		FRHIBufferHandle Dst) = 0;
};

/// @brief Anonymous cross-DLL lookup of the surface-cache service (`nullptr` when not installed).
[[nodiscard]] inline ISurfaceCacheService* GetSurfaceCache() noexcept
{
	return GetService<ISurfaceCacheService>();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 7) The standard GLSL snippet every consumer of the card set includes
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The canonical GLSL a compute / fragment pass prepends to SAMPLE the surface cache.
///
/// It is a pure TEXT constant (no shader compiler, no SPIR-V): the renderer's
/// `CompileGlslStageToSpirv` turns it into bytecode at run time, exactly like `KVoxelSdfGlsl`.
///
/// What it encodes (every rule of the CPU capture, so GPU and CPU cannot disagree):
///   - the `FSurfaceCacheCardGpu` record layout (six `vec4` rows + one `uvec4`, **112 B**, std430), whose
///     first half is OBJECT-LOCAL (centre + extents + atlas rect) and whose `WorldAxis*` / `WorldOrigin`
///     rows are WORLD space (SC-01);
///   - `SurfaceCacheCardWorldVector` / `SurfaceCacheCardWorldNormal`, the object-local -> world mapping
///     through the card's orthonormalized world basis, with the `bAxisXFlipped` compensation a mirrored
///     instance needs -- this is what makes direct light and the sky dome correct under rotation;
///   - the card projection `u/v` from the object-local position, and the texel-exact atlas address
///     (`floor(local * rect) + rect.xy + 0.5`, so a bilinear tap lands on a texel CENTRE and can never
///     sample a neighbouring card through the atlas seam);
///   - the **anti-leak depth gate** (`abs(localDepth - cardDepth) < DepthTolerance`): the one test that
///     keeps light from bleeding through a thin wall into the surface behind it;
///   - the **normal^4 six-face blend** (`w = pow(max(dot(N, CardNormal), 0), 4)`), evaluated in WORLD
///     space and normalized so the result is an energy-correct average of the faces a point can see;
///   - `SurfaceCacheCardChebyshevWeight`, the probe-side depth weight (DDGI's variance test);
///   - **SC-06**: `SurfaceCacheMeshCards` (`CardLookup[6]`) plus `SurfaceCacheBlendRadianceForObject`,
///     the O(6) sampler that reads ONE per-object record instead of scanning the whole card table;
///   - **SC-09**: `SurfaceCacheCardAtlasUvBilinear` (the 127/128 virtual-page address a `LinearClamp`
///     tap needs) and `SurfaceCacheConeMipLevel` (the cone -> mip rule);
///   - **SC-08**: `SurfaceCacheDepthGate16` (the `1.0` empty sentinel) and the two decode helpers for
///     the `SqrtAlbedo` capture encoding.
#include "Shaders/KSurfaceCacheGlsl.glsl.h"

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 8) W3-2 GLSL: the card tile, the local light, the shadow mask and the slope-adaptive bias
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief SC-07: the `8 x 8` tile codec, the local-light record and the shadow-mask helpers.
///
/// Declares NO descriptor binding (every buffer is the CALLER's), so a consumer can append it to any
/// kernel without disturbing the Set 0 slot layout. It is the GLSL half of:
///   - `PackSurfaceCacheCardTile` / `UnpackSurfaceCacheCardTile` (`LumenCardTile.ush:20-35`),
///   - `FSurfaceCacheLightGpu` / `ComputeSurfaceCacheLocalLightAttenuation`,
///   - `EncodeSurfaceCacheShadowMask` / `ReadSurfaceCacheShadowMask` (`LumenSceneDirectLighting.ush:101-155`),
///   - `ComputeCardBiasForShadowing` / `ComputeCardDistanceBasedHeightfieldBias`
///     (`LumenSceneLighting.ush:17-36`).
#include "Shaders/KSurfaceCacheCardTileGlsl.glsl.h"

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 9) W3-2 GLSL: the sky L2 SH with the CosThetaAO cone (`SHCommon.ush` convention)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief SC-10: `SurfaceCacheEvaluateSkyShIrradianceAoCone`, the GLSL twin of the CPU function.
///
/// The basis is `Sh9EvaluateBasis`'s (this header's convention), and the cone weights are UE's
/// `EvaluateSHIrradiance` factors normalized by their `CosThetaAO == 0` value, so `CosThetaAO == 0`
/// reproduces the un-coned irradiance exactly. No binding is declared: the nine coefficients arrive as a
/// value (`SurfaceCacheSkySh9`), which is what lets the relight kernel read them from its uniform block.
#include "Shaders/KSurfaceCacheSkyShGlsl.glsl.h"

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 10) W3-2 GLSL: the octahedral RadianceCache interpolation layer (parallax + cone mip + stochastic)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief SC-13: `SurfaceCacheSampleRadianceCacheInterpolated`, the GLSL twin of the CPU sampler.
///
/// Ported from UE 5.6 `LumenRadianceCacheInterpolation.ush:277-440` +
/// `StochasticLightingUpsample.ush:51-87` + `Common.ush:2009-2036`. The probe atlas is passed as a
/// `sampler2D` FUNCTION PARAMETER (legal GLSL, and it declares no binding), laid out as
/// `(ProbesX * Res) x (ProbesY * ProbesZ * Res)` texels with the probe `(X, Y, Z)` starting at
/// `(X * Res, (Y + Z * ProbesY) * Res)`. Bilinear taps are clamped to the probe's inner
/// `[0.5, Res - 0.5]` texel centres, so a probe can never bleed into its neighbour (the SC-09 rule).
#include "Shaders/KSurfaceCacheRadianceCacheGlsl.glsl.h"

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 11) W3-2 GLSL: the feedback record + the GPU-side dedupe key (`GPUFeedbackCompaction.usf`)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief SC-13: the feedback record codec and the Murmur dedupe key a consumer pass uses.
///
/// Ported from UE 5.6 `GPUFeedbackCompaction.usf:69-180` + `LumenSurfaceCacheFeedback.cpp:301-380`.
/// The buffer itself is the caller's; this snippet only provides the packing, the key and the
/// compare-and-swap step, so a producer kernel and `Maho::StreamingFeedbackHashKey` cannot disagree.
#include "Shaders/KSurfaceCacheFeedbackGlsl.glsl.h"

} // namespace Maho
