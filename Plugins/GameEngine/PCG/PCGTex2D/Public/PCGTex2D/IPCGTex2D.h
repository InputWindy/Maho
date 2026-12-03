/// @file
/// @brief Pure interface for the CPU PROCEDURAL 2D TEXTURE mechanism (`IPCGTex2DService`): ground
///        water/wetness/oil/wear masks, seamless ground detail + slope normals, road markings, soft
///        particle flipbooks, additive FX atlases, bullet-decal atlases and weathered stencil signs.
///
/// Design red lines this header encodes (each one is a build-level guarantee, not a convention):
///   - **ZERO third-party image library.** There is no stb_image / FreeImage / OpenCV / libpng include
///     anywhere in this target: the value noise, the periodic (tiling) fBm, the anti-aliased line
///     rasterizer, the 5x7 stencil font, the height-to-normal derivation and the bitmap font are all
///     implemented in plain C++20.
///   - **ZERO GPU / RHI / render dependency.** Every generator answers with `FPCGImage2D`, a plain
///     `Width x Height x 4` RGBA8 CPU buffer that a caller hands to `IRHI::UploadTexture` when it wants
///     one. A CLI / server / headless process can bake the whole texture set with no device at all.
///   - **ZERO app assumption.** The header never mentions a level, a weapon, a decal component or an
///     entity: it speaks about puddles, world-metres, cells and signs, and the project side composes
///     those into its own material / VFX / audio decisions.
///   - **Every field that names a category is called `Type`** (`EPCGSignType`), never `Kind`, and every
///     enum is a frozen `std::uint8_t` ordinal because a script binding packs the ordinal into a number.
///
/// @note Pixel conventions, uniform across every producer in this API:
///       - **Tightly packed RGBA8**, row-major, top-left origin, `Width * Height * 4` bytes, no padding,
///         no row stride and no colour-space conversion (the bytes are linear 0..255 values).
///       - **World mapping for the ground generators**: `X` grows to the right (pixel column) and `Z`
///         grows downward (pixel row), so `(OriginX, OriginZ)` is the top-left world corner and the
///         texture covers `WorldSize` metres to the right and downward.
///       - **Channel meanings are frozen** (the shader side reads them by name, never by guesswork); each
///         generator documents its own channel table.
///       - **Determinism is a contract**: the same descriptors and the same `Seed` reproduce the very
///         same bytes on every run and every machine (a fixed integer hash, no `<random>` state).
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <type_traits>
#include <vector>

namespace Maho
{

/// @brief One CPU RGBA8 image: the value ABI every generator returns.
///
/// `Rgba8` is tightly packed (`Width * Height * 4`), top-left origin, row-major. `IsValid()` is the one
/// gate a caller has to check before uploading: a generator that rejects a degenerate descriptor answers
/// with an all-zero image (`Width == 0`) instead of a partially filled one.
struct FPCGImage2D
{
	std::uint32_t          Width  = 0;
	std::uint32_t          Height = 0;
	std::vector<std::byte> Rgba8; ///< tightly packed Width * Height * 4 bytes

	/// @brief `true` when the extent is non-zero and the buffer is exactly `Width * Height * 4` bytes.
	[[nodiscard]] bool IsValid() const noexcept
	{
		return Width > 0 && Height > 0
			&& Rgba8.size() == static_cast<std::size_t>(Width) * Height * 4u;
	}
};

/// @brief One elliptical puddle, in world metres on the ground plane (`X` / `Z`).
struct FPCGPuddleDesc
{
	float CenterX = 0.0f;
	float CenterZ = 0.0f;
	float RadiusX = 2.0f;
	float RadiusZ = 2.0f;
	float Depth   = 0.2f;
};

/// @brief The multi-channel ground mask request (the `Rb` ground-data map of the reference scene).
///
/// Channel table of the produced image:
///   - **R** = local ground height in metres, quantized over `[0 .. 1]`; the water plane sits at
///     `WaterLevel`, so `R/255 < WaterLevel` is dry ground and `R/255 > WaterLevel` is standing water.
///   - **G** = wetness `[0 .. 1]` (a wider, softer footprint than the water itself).
///   - **B** = oil / fuel staining `[0 .. 1]`.
///   - **A** = traffic wear `[0 .. 1]` (polished wheel lanes and scuffed pedestrian flow).
struct FPCGGroundMaskDesc
{
	std::uint32_t               Resolution = 512;
	float                       OriginX    = -44.0f;
	float                       OriginZ    = -40.0f;
	float                       WorldSize  = 80.0f;
	float                       WaterLevel = 0.385f;
	std::vector<FPCGPuddleDesc> Puddles;
	std::uint32_t               Seed       = 11u;
};

/// @brief The road-marking request (the `Pb` painted-lines map of the reference scene).
///
/// Channel table of the produced image:
///   - **R** = yellow paint (berth lines, hazard frames, edge ticks).
///   - **G** = white paint (parking grid, safety aisle, direction arrows).
///   - **B** = black rubber (tyre scuffs and skid arcs).
///   - **A** = coverage (`max(R, G, B)`), so a decal pass can use the image as one overlay mask.
struct FPCGGroundMarksDesc
{
	std::uint32_t Resolution = 1024;
	float         OriginX    = -40.0f;
	float         OriginZ    = -30.0f;
	float         WorldW     = 70.0f;
	float         WorldH     = 60.0f;
	std::uint32_t Seed       = 90210u;
};

/// @brief A seamless (tiling) ground detail/normal pair, sampled by the same UV as the ground mask.
struct FPCGGroundDetailPair
{
	FPCGImage2D Detail; ///< R=fine grain, G=broad mottling, B=crack ridge, A=mid variation
	FPCGImage2D Normal; ///< RG=fine slope, BA=broad slope (0.5 neutral)
};

/// @brief A multi-cell bullet-decal atlas (Albedo + ORM + height-derived Normal, identical layout).
struct FPCGDecalAtlas
{
	FPCGImage2D   Albedo;
	FPCGImage2D   Orm;
	FPCGImage2D   Normal;
	std::uint32_t Cols = 4;
	std::uint32_t Rows = 2;
};

/// @brief The five weathered stencil-sign layouts this generator can compose.
enum class EPCGSignType : std::uint8_t
{
	HazardVoltage = 0, ///< warning triangle + lightning bolt
	HazardWarning = 1, ///< warning triangle + exclamation mark
	BerthNumber   = 2, ///< framed plate: a small caption over a large berth number
	NoEntry       = 3, ///< prohibition ring with a diagonal bar
	StencilLabel  = 4, ///< stencil text only (the industrial part-marking default)
};

/// @brief One procedural sign / stencil request.
struct FPCGSignDesc
{
	EPCGSignType  SignType = EPCGSignType::StencilLabel;
	std::string   Text;       ///< ASCII uppercase/digits rendered via the built-in crisp 5x7 stencil font
	std::uint32_t Width    = 256;
	std::uint32_t Height   = 128;
	FVec4         FgColor{ 0.88f, 0.87f, 0.83f, 1.0f };
	FVec4         BgColor{ 0.0f, 0.0f, 0.0f, 0.0f };
	float         Distress = 0.35f; ///< procedural chipping/scratch weathering [0..1]
	std::uint32_t Seed     = 17u;
};

/// @brief The CPU procedural 2D-texture mechanism.
///
/// The service is a pure function table: it owns no cache, no device and no lock, so every method is
/// `const` and two threads may bake two textures at the same time with zero contention. A caller that
/// wants the bytes on the GPU uploads them itself (this layer never sees a GPU type).
class IPCGTex2DService
{
public:
	virtual ~IPCGTex2DService() = default;

	/// @brief Bakes the four-channel ground mask (`R` height, `G` wetness, `B` oil, `A` wear).
	/// @note A degenerate descriptor (`Resolution == 0` or a non-finite / non-positive `WorldSize`) is
	///       answered with an invalid image, never with a division by zero.
	virtual FPCGImage2D GenerateGroundMask(const FPCGGroundMaskDesc& Desc) const = 0;

	/// @brief Bakes a SEAMLESS detail + slope-normal pair: the detail tiles at UV `[0..1]` forever.
	/// @param Resolution Cell edge in pixels (`0` is answered with an invalid pair).
	/// @param Seed       Deterministic hash seed; the same seed reproduces the same bytes.
	virtual FPCGGroundDetailPair GenerateGroundDetailPair(std::uint32_t Resolution = 512,
		std::uint32_t Seed = 3u) const = 0;

	/// @brief Bakes the anti-aliased road-marking overlay (yellow / white / rubber scuffs).
	virtual FPCGImage2D GenerateGroundMarks(const FPCGGroundMarksDesc& Desc) const = 0;

	/// @brief Bakes the 4x2 smoke/fire flipbook: RG = fluffy sphere normal, B = thickness, A = density.
	/// @param CellSize Edge of ONE cell; the result is `4 * CellSize` wide and `2 * CellSize` tall.
	virtual FPCGImage2D GenerateSmokeFireFlipbook(std::uint32_t CellSize = 128,
		std::uint32_t Seed = 9173u) const = 0;

	/// @brief Bakes the 4x2 additive FX atlas (spark stars, soft glows, stretched beams, flashes).
	/// @note This atlas is authored PREMULTIPLIED for an additive blend: RGB is `colour * intensity` and
	///       A repeats the intensity, so an `(ONE, ONE)` pass is exact and the empty area is true black.
	virtual FPCGImage2D GenerateAdditiveFxAtlas(std::uint32_t CellSize = 128,
		std::uint32_t Seed = 4441u) const = 0;

	/// @brief Bakes the 4x2 bullet-decal atlas (Albedo, ORM and a height-gradient Normal).
	///
	/// Cells, left to right then top to bottom: concrete crater, metal puncture, wood splinter, glass
	/// spiderweb, explosion scorch, soot stain, a second concrete crater and a second metal puncture.
	/// The Normal's `B` channel is the surface `Z` (a flat surface therefore reads ~255), so a shader can
	/// reconstruct it with `n = normalize(rg * 2 - 1, b)`.
	virtual FPCGDecalAtlas GenerateDecalAtlas(std::uint32_t CellSize = 128,
		std::uint32_t Seed = 1337u) const = 0;

	/// @brief Bakes one weathered sign / stencil plate (vector frame + 5x7 font + chipping).
	virtual FPCGImage2D GenerateSignTexture(const FPCGSignDesc& Desc) const = 0;

	/// @brief Bakes the 256x256 high-frequency white-noise texture the volumetric-cloud shader samples.
	virtual FPCGImage2D GenerateWhiteNoise256(std::uint32_t Seed = 2654435769u) const = 0;

	/// @brief Bilinearly samples the mask's `R` channel and answers `height - WaterLevel` in metres.
	///
	/// A positive answer is standing water (its magnitude is the depth), a negative answer is dry ground.
	/// Out-of-bounds world coordinates are clamped to the mask border, and an invalid mask answers a
	/// negative value, so a caller may feed the result straight into a "did this step splash?" test.
	virtual float SampleGroundPuddleDepth(const FPCGImage2D& Mask, const FPCGGroundMaskDesc& Desc,
		float WorldX, float WorldZ) const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup of the procedural 2D-texture service (`nullptr` when absent).
[[nodiscard]] inline IPCGTex2DService* GetPCGTex2DService() noexcept
{
	return GetService<IPCGTex2DService>();
}

static_assert(std::is_trivially_copyable_v<FPCGPuddleDesc>
		&& std::is_trivially_copyable_v<FPCGGroundMarksDesc>,
	"A descriptor made only of scalars stays trivially copyable (it may cross the boundary by value)");

static_assert(!std::is_trivially_copyable_v<FPCGGroundMaskDesc> && !std::is_trivially_copyable_v<FPCGSignDesc>,
	"A descriptor that owns a std::string / std::vector must never be memcpy'd across the DLL boundary");

static_assert(sizeof(EPCGSignType) == 1, "EPCGSignType is a frozen std::uint8_t ordinal (script ABI)");

static_assert(!std::is_polymorphic_v<FPCGImage2D> && std::is_default_constructible_v<FPCGImage2D>,
	"FPCGImage2D must stay a vtable-free value: a project memcpys its bytes into its own upload "
	"descriptor, so no virtual function may ever appear in this ABI");

} // namespace Maho