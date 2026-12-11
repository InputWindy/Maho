/// @file
/// @brief The DECLARATIVE variant domain of `GPUDriven`'s draw family: 14 typed axes, a mandatory usage
///        table per shader type, and the ONE pure resolver the five consumers read
///        (plan item **M2-A / F4a**, `docs/MAHO_M2_M3_VARIANTS_AND_MATERIAL_SPLIT_PLAN.md` §一).
///
/// ## The defect this replaces
///
/// The draw family's compile-time variants used to be **14 bare bits** (deleted by this
/// batch) interpreted INDEPENDENTLY in five places:
///
/// | # | consumer | what it did with the bits |
/// |---|---|---|
/// | 1 | shader assembly | `if (flags & bit) Source.append("#define ...")` (twice: vertex + fragment) |
/// | 2 | descriptor layout | `if (flags & bit) Desc.UniformBindingCount = ...` plus six slot helpers |
/// | 3 | bind calls | `if (ShadowBlock.IsValid())` -- a HANDLE standing in for an axis |
/// | 4 | PSO state | `if (flags & bit) Desc.BlendMode = ...` |
/// | 5 | PSO cache key | the raw bit word |
///
/// Five readers of one encoding means five chances to disagree, and no way to ANSWER "which variants
/// exist, and which of them are legal?" -- so a cook could not enumerate them and a test could not prove
/// that an axis that claims to matter actually does.
///
/// ## What this header is
///
///   1. `KGpuDrivenDrawAxes` -- the AXES: 14 typed `FAxisDesc` rows (`MakeAxisTable`, so a malformed table
///      does not compile). The 14 old bits collapse into 11 behaviour axes (three blend bits are ONE
///      4-value axis, two light bits are ONE 3-value axis), plus `PassType`, plus the two INTERFACE axes
///      the bit word never carried (`VertexStreams`, `BindlessMaterials`).
///   2. `KDrawVertexAxes` / `KDrawFragmentAxes` / `KDepthOnlyVertexAxes` -- the USAGE: for EVERY one of the
///      14 axes each shader type says `Consumed` or `NotApplicable(reason)`. A 15th axis added to the table
///      makes all three tables fail to COMPILE (`MakeAxisUsageTable<14>`), which is G4 -- and it does not
///      depend on any compiler warning switch.
///   3. `ResolveGpuDrivenDrawVariant(Type, Axes, Platform)` -- the ONE pure function. It returns
///      `Legality` + `Reason`, the `#define` list (typed, inline, zero-allocation), the descriptor-set
///      layout (counts AND every optional resource's exact slot), the compiled pipeline state, and
///      `PackedAxes` (the PSO cache key). No cvar, no global, no clock, no handle: a hand-made
///      `FGpuDrivenDrawAxes` resolves to the same bytes on a cook machine as on the device.
///   4. `EnumerateGpuDrivenDrawVariants` -- the ONE enumeration, delegating the iteration to the engine's
///      `EnumerateVariantDomain` so a cook and a test walk the domain in the same order.
///   5. The `GPUDriven.Decal` family (`CsmShadow` / `LocalLights` / `Modulate` = 8 combinations), on the
///      same primitive: `KGpuDrivenDecalAxes`, `KDecalFragmentAxes`, `ResolveGpuDrivenDecalVariant`.
///
/// ## Where the `#define`s come from (and why one shared emitter renders them)
///
/// The engine's assembler (`Render/ShaderProgramDesc.h`) emits `FShaderProgramDesc::Defines` in list order
/// DIRECTLY after the `Preamble`'s `#version` line. That is the legal position for a preamble whose first
/// line is the whole prologue -- the DRAW VERTEX stage (`KVertexShaderHeader` is exactly `#version 450\n`),
/// and that stage really does hand its defines to the assembler through `Desc.Defines`.
///
/// The fragment and decal stages are different: their header literals carry `#extension` (and, for the
/// bindless form, the Set 1 `uAlbedo[]` declaration) BEFORE any variant define, and
/// `B7_GPUDrivenCoreTests.h` -- plus this batch's own 16,384-bit-pattern reconciliation -- pins that
/// order BYTE FOR BYTE against the pre-migration builders. The assembler has no `Defines` PART (it has one
/// fixed insertion point), so feeding those two families through `Desc.Defines` would move every
/// `#define` in front of `#extension`, i.e. change the shipped bytes of every bindless and decal variant.
/// They therefore render the SAME `FGpuDrivenDrawDefineEntry` list through `AppendGpuDrivenVariantDefines`
/// (the one function in the engine that spells a `#define` line for this family), which is byte-for-byte
/// what the pre-M2-A builders appended at the same position. That is the whole reason this header owns an
/// emitter at all; when the assembler gains a position-typed `Defines` part, both call sites collapse into
/// `Desc.Defines` with no change to the entry list.
///
/// ## What it deliberately does NOT do
///
///   - no handle, no device, no `IRHI`, no `IRenderService`: "is the shadow buffer valid?" is DATA that the
///     caller resolves BEFORE it builds axes (a failed resource clears the axis). Putting a handle in the
///     legality verdict would make the two drift, which is exactly the defect this batch removes;
///   - no GLSL text, no `#version`, no `FShaderProgramDesc`: it produces the DEFINE LIST, the LAYOUT and
///     the STATE, and a consumer decides which stage texts read them;
///   - no cache and no allocation of its own: the resolution is a value (`std::array` members, fixed-size
///     inline tokens), so it can be copied into a lambda, stored in a test or compared field by field. The
///     ONE function that touches a `std::string` is `AppendGpuDrivenVariantDefines`, which renders an
///     already-decided entry list into an existing buffer and allocates nothing.
#pragma once

#include <RHI/IRHI.h>
#include <Shader/ShaderPlatform.h>
#include <Shader/ShaderVariantDomain.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace Maho::GPUDriven
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The axis VALUES -- one small enum per axis, `Count` last
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// Every value enumerator starts at 0 and is CONTIGUOUS (asserted below), because the enumerator, the
// `PackedAxes` bit packing and the axis table all index by the value. A gap would silently shift a
// variant's cache key, which is the class of bug a hand-written bit constant invites.

/// @brief Which stage family a resolution is for (also the `PassType` axis's value domain).
enum class EGpuDrivenDrawShaderType : std::uint8_t
{
	/// @brief The colour pass's vertex stage (instance transform + quantized streams).
	DrawVertex = 0,
	/// @brief The colour pass's fragment stage (the 18-define shading ladder).
	DrawFragment = 1,
	/// @brief The depth-only / shadow-cascade vertex stage: one stream, no fragment stage, no define.
	DepthOnlyVertex = 2,
	Count = 3,
};

/// @brief Human-readable shader-type name (`"DrawVertex"` / `"DrawFragment"` / `"DepthOnlyVertex"`).
[[nodiscard]] constexpr const char* ToString(EGpuDrivenDrawShaderType Type) noexcept
{
	switch (Type)
	{
	case EGpuDrivenDrawShaderType::DrawVertex:      return "DrawVertex";
	case EGpuDrivenDrawShaderType::DrawFragment:    return "DrawFragment";
	case EGpuDrivenDrawShaderType::DepthOnlyVertex: return "DepthOnlyVertex";
	case EGpuDrivenDrawShaderType::Count:           break;
	}
	return "Unknown";
}

/// @brief `PassType` axis: the colour pipeline, or the depth-only pipeline (no colour attachment, no FS).
enum class EGpuDrivenDrawPassType : std::uint8_t
{
	Color = 0,
	DepthOnly = 1,
	Count = 2,
};

/// @brief `OutputSpace` axis: the legacy `[0,1]`-encoded output or the physical linear-HDR one.
enum class EGpuDrivenDrawOutputType : std::uint8_t
{
	Ldr = 0,
	LinearHdr = 1,
	Count = 2,
};

/// @brief `Environment` axis: whether the view publishes the physical environment block.
enum class EGpuDrivenDrawEnvironmentType : std::uint8_t
{
	Off = 0,
	Physical = 1,
	Count = 2,
};

/// @brief `ShadowAtlas` axis: whether the view samples a CSM cascade atlas.
enum class EGpuDrivenDrawShadowAtlasType : std::uint8_t
{
	Off = 0,
	CascadeAtlas = 1,
	Count = 2,
};

/// @brief `SunShadow` axis: whether the view samples the virtual-shadow-map channel.
enum class EGpuDrivenDrawSunShadowType : std::uint8_t
{
	Off = 0,
	VirtualShadowMap = 1,
	Count = 2,
};

/// @brief `LocalLightMode` axis: no local lights, the flat table, or the table PLUS the froxel grid.
enum class EGpuDrivenDrawLocalLightType : std::uint8_t
{
	/// @brief No local-light storage buffer is declared at all.
	None = 0,
	/// @brief The flat light table (`binding = 15`, storage slot 3).
	FlatTable = 1,
	/// @brief The table AND the per-froxel index grid (`binding = 16`, storage slot 4).
	FroxelGrid = 2,
	Count = 3,
};

/// @brief `IndirectDiffuse` axis: the SurfaceCache + L2 sky-SH channel.
enum class EGpuDrivenDrawGiType : std::uint8_t
{
	Off = 0,
	SurfaceCache = 1,
	Count = 2,
};

/// @brief `IndirectSpecular` axis: the screen-probe + hybrid-reflection pair.
enum class EGpuDrivenDrawSpecularType : std::uint8_t
{
	Off = 0,
	ScreenProbe = 1,
	Count = 2,
};

/// @brief `AmbientOcclusion` axis: the VoxelSDF DFAO clipmap (the only `sampler3D` in Set 0).
enum class EGpuDrivenDrawAoType : std::uint8_t
{
	Off = 0,
	VoxelSdf = 1,
	Count = 2,
};

/// @brief `BlendMode` axis: the PSO's compiled colour-blend recipe (the FOUR buckets' PSOs).
enum class EGpuDrivenDrawBlendType : std::uint8_t
{
	Opaque = 0,
	Alpha = 1,
	Additive = 2,
	Premultiplied = 3,
	Count = 4,
};

/// @brief `DepthConvention` axis: Reverse-Z (default) or a standard `[0,1]` cascade matrix.
enum class EGpuDrivenDrawDepthType : std::uint8_t
{
	ReverseZ = 0,
	Standard = 1,
	Count = 2,
};

/// @brief `DepthBias` axis: the constant + slope depth bias a shadow caster uses.
enum class EGpuDrivenDrawBiasType : std::uint8_t
{
	Off = 0,
	On = 1,
	Count = 2,
};

/// @brief `VertexStreams` axis: which optional vertex attributes the pool geometry really carries.
enum class EGpuDrivenDrawStreamsType : std::uint8_t
{
	/// @brief Position / normal / UV0 only (the three mandatory streams).
	PositionNormalUv0 = 0,
	/// @brief ... plus `location = 3` (tangent, `GD_VERTEX_TANGENT`).
	Tangent = 1,
	/// @brief ... plus `location = 5` (colour, `GD_VERTEX_COLOR`).
	Color = 2,
	/// @brief ... plus both.
	TangentColor = 3,
	Count = 4,
};

/// @brief `BindlessMaterials` axis: the Set 1 bindless albedo table (fragment form only).
enum class EGpuDrivenDrawBindlessType : std::uint8_t
{
	Off = 0,
	On = 1,
	Count = 2,
};

// The contiguity proofs: the enumerator, the packing and the axis table all index by the VALUE, so a gap
// (or a renamed enumerator inserted in the middle) must fail the build of every consumer.
static_assert(static_cast<std::uint8_t>(EGpuDrivenDrawPassType::Color) == 0u
		&& static_cast<std::uint8_t>(EGpuDrivenDrawPassType::Count) == 2u,
	"`PassType` must be a gap-free 2-value domain");
static_assert(static_cast<std::uint8_t>(EGpuDrivenDrawLocalLightType::None) == 0u
		&& static_cast<std::uint8_t>(EGpuDrivenDrawLocalLightType::FroxelGrid) == 2u
		&& static_cast<std::uint8_t>(EGpuDrivenDrawLocalLightType::Count) == 3u,
	"`LocalLightMode` must be a gap-free 3-value domain: the table's ValueCount IS this Count");
static_assert(static_cast<std::uint8_t>(EGpuDrivenDrawBlendType::Opaque) == 0u
		&& static_cast<std::uint8_t>(EGpuDrivenDrawBlendType::Premultiplied) == 3u
		&& static_cast<std::uint8_t>(EGpuDrivenDrawBlendType::Count) == 4u,
	"`BlendMode` must be a gap-free 4-value domain (one value per render-state bucket)");
static_assert(static_cast<std::uint8_t>(EGpuDrivenDrawStreamsType::PositionNormalUv0) == 0u
		&& static_cast<std::uint8_t>(EGpuDrivenDrawStreamsType::TangentColor) == 3u
		&& static_cast<std::uint8_t>(EGpuDrivenDrawStreamsType::Count) == 4u,
	"`VertexStreams` must be the gap-free 2x2 bit-pair (none / tangent / colour / both)");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The axes
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The axis ordinals, in TABLE order. `Count` is the number of axes (G2's bound).
///
/// The order is the plan's (`docs/MAHO_RENDERING_FOUNDATION_F4_PLAN.md` §3.1): the behaviour axes in the
/// order they were introduced, then the two interface axes last, because they change the pipeline's
/// INTERFACE (vertex layout / Set 1 shape) rather than its shading.
enum class EGpuDrivenDrawAxisType : std::uint8_t
{
	PassType = 0,
	OutputSpace = 1,
	Environment = 2,
	ShadowAtlas = 3,
	SunShadow = 4,
	LocalLightMode = 5,
	IndirectDiffuse = 6,
	IndirectSpecular = 7,
	AmbientOcclusion = 8,
	BlendMode = 9,
	DepthConvention = 10,
	DepthBias = 11,
	VertexStreams = 12,
	BindlessMaterials = 13,
	Count = 14,
};

/// @brief How many axes the draw family has (`EGApuDrivenDrawAxisType::Count`, spelled for arithmetic).
inline constexpr std::uint32_t KGpuDrivenDrawAxisCount = 14u;

/// @brief THE axis table: one row per axis, `ValueCount` == the enum's `Count`, names unique.
///
/// `MakeAxisTable` is `consteval`: an index that is not its own position, a `ValueCount` of 0, an empty
/// name or a duplicate name DOES NOT COMPILE. `bInterface` marks the three axes that change the pipeline's
/// interface (the vertex layout for `PassType` / `VertexStreams`, the Set 1 shape for `BindlessMaterials`).
inline constexpr auto KGpuDrivenDrawAxes = ::Maho::MakeAxisTable(std::array<::Maho::FAxisDesc, KGpuDrivenDrawAxisCount>{ {
	{ 0u, "PassType", 2u, true },
	{ 1u, "OutputSpace", 2u, false },
	{ 2u, "Environment", 2u, false },
	{ 3u, "ShadowAtlas", 2u, false },
	{ 4u, "SunShadow", 2u, false },
	{ 5u, "LocalLightMode", 3u, false },
	{ 6u, "IndirectDiffuse", 2u, false },
	{ 7u, "IndirectSpecular", 2u, false },
	{ 8u, "AmbientOcclusion", 2u, false },
	{ 9u, "BlendMode", 4u, false },
	{ 10u, "DepthConvention", 2u, false },
	{ 11u, "DepthBias", 2u, false },
	{ 12u, "VertexStreams", 4u, true },
	{ 13u, "BindlessMaterials", 2u, true },
} });

static_assert(KGpuDrivenDrawAxes.size() == KGpuDrivenDrawAxisCount,
	"G2: the axis table must have exactly `EGpuDrivenDrawAxisType::Count` rows");

/// @brief ONE assignment of the 14 axes -- the typed replacement for the 14-bit word.
///
/// The DEFAULTS are the pre-existing "no bit set" state (LDR, no environment, no atlas, no GI, opaque,
/// Reverse-Z, no bias, three mandatory streams, no bindless). They are deliberately NOT a quality preset:
/// a caller that wants the high-quality stack must SAY so, so a default-constructed record can never
/// quietly arm six channels.
struct FGpuDrivenDrawAxes
{
	EGpuDrivenDrawPassType          Pass             = EGpuDrivenDrawPassType::Color;
	EGpuDrivenDrawOutputType        Output           = EGpuDrivenDrawOutputType::Ldr;
	EGpuDrivenDrawEnvironmentType   Environment      = EGpuDrivenDrawEnvironmentType::Off;
	EGpuDrivenDrawShadowAtlasType   ShadowAtlas      = EGpuDrivenDrawShadowAtlasType::Off;
	EGpuDrivenDrawSunShadowType     SunShadow        = EGpuDrivenDrawSunShadowType::Off;
	EGpuDrivenDrawLocalLightType    LocalLightMode   = EGpuDrivenDrawLocalLightType::None;
	EGpuDrivenDrawGiType            IndirectDiffuse  = EGpuDrivenDrawGiType::Off;
	EGpuDrivenDrawSpecularType      IndirectSpecular = EGpuDrivenDrawSpecularType::Off;
	EGpuDrivenDrawAoType            AmbientOcclusion = EGpuDrivenDrawAoType::Off;
	EGpuDrivenDrawBlendType         BlendMode        = EGpuDrivenDrawBlendType::Opaque;
	EGpuDrivenDrawDepthType         DepthConvention  = EGpuDrivenDrawDepthType::ReverseZ;
	EGpuDrivenDrawBiasType          DepthBias        = EGpuDrivenDrawBiasType::Off;
	EGpuDrivenDrawStreamsType       VertexStreams    = EGpuDrivenDrawStreamsType::PositionNormalUv0;
	EGpuDrivenDrawBindlessType      BindlessMaterials = EGpuDrivenDrawBindlessType::Off;

	/// @brief `true` when every axis holds a value its own `Count` covers.
	[[nodiscard]] constexpr bool IsInRange() const noexcept
	{
		return static_cast<std::uint8_t>(Pass) < static_cast<std::uint8_t>(EGpuDrivenDrawPassType::Count)
			&& static_cast<std::uint8_t>(Output) < static_cast<std::uint8_t>(EGpuDrivenDrawOutputType::Count)
			&& static_cast<std::uint8_t>(Environment)
				< static_cast<std::uint8_t>(EGpuDrivenDrawEnvironmentType::Count)
			&& static_cast<std::uint8_t>(ShadowAtlas)
				< static_cast<std::uint8_t>(EGpuDrivenDrawShadowAtlasType::Count)
			&& static_cast<std::uint8_t>(SunShadow)
				< static_cast<std::uint8_t>(EGpuDrivenDrawSunShadowType::Count)
			&& static_cast<std::uint8_t>(LocalLightMode)
				< static_cast<std::uint8_t>(EGpuDrivenDrawLocalLightType::Count)
			&& static_cast<std::uint8_t>(IndirectDiffuse)
				< static_cast<std::uint8_t>(EGpuDrivenDrawGiType::Count)
			&& static_cast<std::uint8_t>(IndirectSpecular)
				< static_cast<std::uint8_t>(EGpuDrivenDrawSpecularType::Count)
			&& static_cast<std::uint8_t>(AmbientOcclusion)
				< static_cast<std::uint8_t>(EGpuDrivenDrawAoType::Count)
			&& static_cast<std::uint8_t>(BlendMode)
				< static_cast<std::uint8_t>(EGpuDrivenDrawBlendType::Count)
			&& static_cast<std::uint8_t>(DepthConvention)
				< static_cast<std::uint8_t>(EGpuDrivenDrawDepthType::Count)
			&& static_cast<std::uint8_t>(DepthBias)
				< static_cast<std::uint8_t>(EGpuDrivenDrawBiasType::Count)
			&& static_cast<std::uint8_t>(VertexStreams)
				< static_cast<std::uint8_t>(EGpuDrivenDrawStreamsType::Count)
			&& static_cast<std::uint8_t>(BindlessMaterials)
				< static_cast<std::uint8_t>(EGpuDrivenDrawBindlessType::Count);
	}

	/// @brief `true` when both records hold the same value on every axis.
	[[nodiscard]] constexpr bool operator==(const FGpuDrivenDrawAxes& Rhs) const noexcept
	{
		return Pass == Rhs.Pass && Output == Rhs.Output && Environment == Rhs.Environment
			&& ShadowAtlas == Rhs.ShadowAtlas && SunShadow == Rhs.SunShadow
			&& LocalLightMode == Rhs.LocalLightMode && IndirectDiffuse == Rhs.IndirectDiffuse
			&& IndirectSpecular == Rhs.IndirectSpecular && AmbientOcclusion == Rhs.AmbientOcclusion
			&& BlendMode == Rhs.BlendMode && DepthConvention == Rhs.DepthConvention
			&& DepthBias == Rhs.DepthBias && VertexStreams == Rhs.VertexStreams
			&& BindlessMaterials == Rhs.BindlessMaterials;
	}
};

/// @brief The value of ONE axis, as the index the table's `ValueCount` bounds.
[[nodiscard]] constexpr std::uint32_t GetGpuDrivenDrawAxisValue(const FGpuDrivenDrawAxes& Axes,
	std::uint32_t AxisIndex) noexcept
{
	switch (AxisIndex)
	{
	case 0u:  return static_cast<std::uint32_t>(Axes.Pass);
	case 1u:  return static_cast<std::uint32_t>(Axes.Output);
	case 2u:  return static_cast<std::uint32_t>(Axes.Environment);
	case 3u:  return static_cast<std::uint32_t>(Axes.ShadowAtlas);
	case 4u:  return static_cast<std::uint32_t>(Axes.SunShadow);
	case 5u:  return static_cast<std::uint32_t>(Axes.LocalLightMode);
	case 6u:  return static_cast<std::uint32_t>(Axes.IndirectDiffuse);
	case 7u:  return static_cast<std::uint32_t>(Axes.IndirectSpecular);
	case 8u:  return static_cast<std::uint32_t>(Axes.AmbientOcclusion);
	case 9u:  return static_cast<std::uint32_t>(Axes.BlendMode);
	case 10u: return static_cast<std::uint32_t>(Axes.DepthConvention);
	case 11u: return static_cast<std::uint32_t>(Axes.DepthBias);
	case 12u: return static_cast<std::uint32_t>(Axes.VertexStreams);
	case 13u: return static_cast<std::uint32_t>(Axes.BindlessMaterials);
	default:  return 0u;
	}
}

/// @brief Builds an axis record from one value index per axis (`Values.size()` MUST be the axis count).
///
/// An out-of-range value is CLAMPED to 0 (and `IsInRange` is what a caller checks); the enumerator only
/// ever hands in values the table produced, so the clamp is a total-function guard, not a decision.
[[nodiscard]] constexpr FGpuDrivenDrawAxes MakeGpuDrivenDrawAxes(
	std::span<const std::uint32_t> Values) noexcept
{
	auto ValueAt = [Values](std::uint32_t AxisIndex) -> std::uint8_t
	{
		if (AxisIndex >= Values.size())
		{
			return 0u;
		}
		const std::uint32_t Count = KGpuDrivenDrawAxes[AxisIndex].ValueCount;
		return static_cast<std::uint8_t>(Values[AxisIndex] < Count ? Values[AxisIndex] : 0u);
	};
	FGpuDrivenDrawAxes Axes{};
	Axes.Pass              = static_cast<EGpuDrivenDrawPassType>(ValueAt(0u));
	Axes.Output            = static_cast<EGpuDrivenDrawOutputType>(ValueAt(1u));
	Axes.Environment       = static_cast<EGpuDrivenDrawEnvironmentType>(ValueAt(2u));
	Axes.ShadowAtlas       = static_cast<EGpuDrivenDrawShadowAtlasType>(ValueAt(3u));
	Axes.SunShadow         = static_cast<EGpuDrivenDrawSunShadowType>(ValueAt(4u));
	Axes.LocalLightMode    = static_cast<EGpuDrivenDrawLocalLightType>(ValueAt(5u));
	Axes.IndirectDiffuse   = static_cast<EGpuDrivenDrawGiType>(ValueAt(6u));
	Axes.IndirectSpecular  = static_cast<EGpuDrivenDrawSpecularType>(ValueAt(7u));
	Axes.AmbientOcclusion  = static_cast<EGpuDrivenDrawAoType>(ValueAt(8u));
	Axes.BlendMode         = static_cast<EGpuDrivenDrawBlendType>(ValueAt(9u));
	Axes.DepthConvention   = static_cast<EGpuDrivenDrawDepthType>(ValueAt(10u));
	Axes.DepthBias         = static_cast<EGpuDrivenDrawBiasType>(ValueAt(11u));
	Axes.VertexStreams     = static_cast<EGpuDrivenDrawStreamsType>(ValueAt(12u));
	Axes.BindlessMaterials = static_cast<EGpuDrivenDrawBindlessType>(ValueAt(13u));
	return Axes;
}

// ── The packing: `PackedAxes` is the PSO cache key's ONE variant field ────────────────────────────
//
// Fixed-width, gap-free bit segments in axis order, `ceil(log2(ValueCount))` bits each (17 bits total, so
// it fits the `std::uint32_t` the key stores). It is a BIJECTION over the domain (proved by the Sandbox's
// pack/unpack gate) and it carries no padding, no type tag and no legacy bit: two runs of the same frame
// produce the same word, and the old 14-bit word can never be confused with it.

/// @brief The bit layout of `PackedAxes`: a shift and a width per axis, plus the total.
struct FGpuDrivenDrawAxisPacking
{
	std::array<std::uint8_t, KGpuDrivenDrawAxisCount> Shift{};
	std::array<std::uint8_t, KGpuDrivenDrawAxisCount> Width{};
	std::uint8_t TotalBits = 0u;
};

/// @brief Derives the bit layout from the table (`ceil(log2(ValueCount))` bits per axis, in axis order).
[[nodiscard]] consteval FGpuDrivenDrawAxisPacking MakeGpuDrivenDrawAxisPacking() noexcept
{
	FGpuDrivenDrawAxisPacking Packing{};
	std::uint32_t             Shift = 0u;
	for (std::uint32_t Axis = 0u; Axis < KGpuDrivenDrawAxisCount; ++Axis)
	{
		const std::uint32_t ValueCount = KGpuDrivenDrawAxes[Axis].ValueCount;
		std::uint32_t       Width      = 0u;
		while ((1ull << Width) < static_cast<unsigned long long>(ValueCount))
		{
			++Width;
		}
		Packing.Shift[Axis] = static_cast<std::uint8_t>(Shift);
		Packing.Width[Axis] = static_cast<std::uint8_t>(Width);
		Shift += Width;
	}
	Packing.TotalBits = static_cast<std::uint8_t>(Shift);
	return Packing;
}

/// @brief THE packing table (17 bits for the 14 axes).
inline constexpr FGpuDrivenDrawAxisPacking KGpuDrivenDrawAxisPacking = MakeGpuDrivenDrawAxisPacking();

static_assert(KGpuDrivenDrawAxisPacking.TotalBits <= 32u,
	"`PackedAxes` must fit the `std::uint32_t` the PSO cache key stores");

/// @brief The width mask of one segment (`(1 << Width) - 1`, or `0` for a pinned axis).
[[nodiscard]] constexpr std::uint32_t GetGpuDrivenDrawAxisMask(std::uint32_t AxisIndex) noexcept
{
	const std::uint32_t Width = KGpuDrivenDrawAxisPacking.Width[AxisIndex];
	return (Width == 0u) ? 0u : ((1u << Width) - 1u);
}

/// @brief Packs the axes into the deterministic, padding-free `std::uint32_t` the PSO key stores.
[[nodiscard]] constexpr std::uint32_t PackGpuDrivenDrawAxes(const FGpuDrivenDrawAxes& Axes) noexcept
{
	std::uint32_t Packed = 0u;
	for (std::uint32_t Axis = 0u; Axis < KGpuDrivenDrawAxisCount; ++Axis)
	{
		const std::uint32_t Value = GetGpuDrivenDrawAxisValue(Axes, Axis) & GetGpuDrivenDrawAxisMask(Axis);
		Packed |= Value << KGpuDrivenDrawAxisPacking.Shift[Axis];
	}
	return Packed;
}

/// @brief Decodes one `PackedAxes` word back into axes (`Pack(Unpack(x)) == x`, the Sandbox's bijection).
[[nodiscard]] constexpr FGpuDrivenDrawAxes UnpackGpuDrivenDrawAxes(std::uint32_t Packed) noexcept
{
	std::array<std::uint32_t, KGpuDrivenDrawAxisCount> Values{};
	for (std::uint32_t Axis = 0u; Axis < KGpuDrivenDrawAxisCount; ++Axis)
	{
		Values[Axis] =
			(Packed >> KGpuDrivenDrawAxisPacking.Shift[Axis]) & GetGpuDrivenDrawAxisMask(Axis);
	}
	return MakeGpuDrivenDrawAxes(std::span<const std::uint32_t>(Values.data(), Values.size()));
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The usage tables (G4: a 15th axis cannot be forgotten)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// `Consumed` means: changing this axis changes at least one field of this type's resolution -- its
// `#define` list, its descriptor-set layout, or its compiled pipeline state. That is a CHECKABLE
// statement (the Sandbox's G5b walks the legal domain and requires a pair of combinations that differ in
// THIS axis only and in at least one output), so "declared Consumed but never read" is a test failure
// rather than a comment.
//
// `NotApplicable` needs a REASON, and each one below says exactly why no field of this type's resolution
// can move.

/// @brief The three `PassType`-pinned types' verdict on `PassType` (`MakeAxisUsageTable`'s reason rule).
inline constexpr std::string_view KPassTypePinnedReason =
	"the shader TYPE is derived from this axis (DrawVertex / DrawFragment exist only for Color, "
	"DepthOnlyVertex only for DepthOnly): legality rejects every other value, so no legal pair differs";

/// @brief `DrawVertex`'s usage table: every axis whose output this stage owns (the two stream defines, the
///        descriptor-set layout and the compiled state) is consumed; `OutputSpace` is not.
inline constexpr auto KDrawVertexAxes =
	::Maho::MakeAxisUsageTable<KGpuDrivenDrawAxisCount>(std::array<::Maho::FAxisUsageEntry, 14>{ {
		{ 0u, ::Maho::EAxisUsageType::NotApplicable, KPassTypePinnedReason },
		{ 1u, ::Maho::EAxisUsageType::NotApplicable,
			"the linear-output define is a FRAGMENT-stage define (`GD_LINEAR_OUTPUT` selects the colour "
			"write): the vertex stage reads none of it, and it moves no layout or state field" },
		{ 2u, ::Maho::EAxisUsageType::Consumed, {} },
		{ 3u, ::Maho::EAxisUsageType::Consumed, {} },
		{ 4u, ::Maho::EAxisUsageType::Consumed, {} },
		{ 5u, ::Maho::EAxisUsageType::Consumed, {} },
		{ 6u, ::Maho::EAxisUsageType::Consumed, {} },
		{ 7u, ::Maho::EAxisUsageType::Consumed, {} },
		{ 8u, ::Maho::EAxisUsageType::Consumed, {} },
		{ 9u, ::Maho::EAxisUsageType::Consumed, {} },
		{ 10u, ::Maho::EAxisUsageType::Consumed, {} },
		{ 11u, ::Maho::EAxisUsageType::Consumed, {} },
		{ 12u, ::Maho::EAxisUsageType::Consumed, {} },
		{ 13u, ::Maho::EAxisUsageType::Consumed, {} },
	} });

/// @brief `DrawFragment`'s usage table (the shading ladder: 13 of the 14 axes move it).
inline constexpr auto KDrawFragmentAxes =
	::Maho::MakeAxisUsageTable<KGpuDrivenDrawAxisCount>(std::array<::Maho::FAxisUsageEntry, 14>{ {
		{ 0u, ::Maho::EAxisUsageType::NotApplicable, KPassTypePinnedReason },
		{ 1u, ::Maho::EAxisUsageType::Consumed, {} },
		{ 2u, ::Maho::EAxisUsageType::Consumed, {} },
		{ 3u, ::Maho::EAxisUsageType::Consumed, {} },
		{ 4u, ::Maho::EAxisUsageType::Consumed, {} },
		{ 5u, ::Maho::EAxisUsageType::Consumed, {} },
		{ 6u, ::Maho::EAxisUsageType::Consumed, {} },
		{ 7u, ::Maho::EAxisUsageType::Consumed, {} },
		{ 8u, ::Maho::EAxisUsageType::Consumed, {} },
		{ 9u, ::Maho::EAxisUsageType::Consumed, {} },
		{ 10u, ::Maho::EAxisUsageType::Consumed, {} },
		{ 11u, ::Maho::EAxisUsageType::Consumed, {} },
		{ 12u, ::Maho::EAxisUsageType::Consumed, {} },
		{ 13u, ::Maho::EAxisUsageType::Consumed, {} },
	} });

/// @brief `DepthOnlyVertex`'s usage table: no define, no colour channel -- only the four axes its layout /
///        state really read (the depth-only pipeline still declares the uniform / storage slots the
///        `Environment` and `LocalLightMode` axes add, exactly as it did before this batch).
inline constexpr auto KDepthOnlyVertexAxes =
	::Maho::MakeAxisUsageTable<KGpuDrivenDrawAxisCount>(std::array<::Maho::FAxisUsageEntry, 14>{ {
		{ 0u, ::Maho::EAxisUsageType::NotApplicable, KPassTypePinnedReason },
		{ 1u, ::Maho::EAxisUsageType::NotApplicable,
			"a depth-only pass owns no colour attachment: the linear-output define belongs to the colour "
			"fragment stage, so no field of this resolution moves" },
		{ 2u, ::Maho::EAxisUsageType::Consumed, {} },
		{ 3u, ::Maho::EAxisUsageType::NotApplicable,
			"a cascade atlas is a RECEIVER channel: legality requires PassType == Color, so every legal "
			"depth-only pair holds this axis at Off" },
		{ 4u, ::Maho::EAxisUsageType::NotApplicable,
			"the virtual shadow map is a RECEIVER channel: legality requires PassType == Color, so every "
			"legal depth-only pair holds this axis at Off" },
		{ 5u, ::Maho::EAxisUsageType::Consumed, {} },
		{ 6u, ::Maho::EAxisUsageType::NotApplicable,
			"the SurfaceCache channel needs the physical environment AND a colour pass; legality pins it "
			"Off for DepthOnly" },
		{ 7u, ::Maho::EAxisUsageType::NotApplicable,
			"the screen-probe pair depends on IndirectDiffuse, which legality pins Off for DepthOnly" },
		{ 8u, ::Maho::EAxisUsageType::NotApplicable,
			"the VoxelSDF DFAO modulates the colour stage's sky term; legality pins it Off for DepthOnly" },
		{ 9u, ::Maho::EAxisUsageType::NotApplicable,
			"a depth-only PSO has no blend state at all: legality rejects any non-Opaque value" },
		{ 10u, ::Maho::EAxisUsageType::Consumed, {} },
		{ 11u, ::Maho::EAxisUsageType::Consumed, {} },
		{ 12u, ::Maho::EAxisUsageType::NotApplicable,
			"the depth-only pipeline binds ONE 8 B position stream; legality rejects every other value, "
			"and the stream SET itself comes from the vertex factory, not from this record" },
		{ 13u, ::Maho::EAxisUsageType::NotApplicable,
			"a depth-only pipeline has no fragment stage to sample the Set 1 table: legality rejects On" },
	} });

/// @brief `true` when `Type` reads `AxisIndex` (the G5b gate's input).
[[nodiscard]] constexpr bool IsGpuDrivenDrawAxisConsumed(EGpuDrivenDrawShaderType Type,
	std::uint32_t AxisIndex) noexcept
{
	switch (Type)
	{
	case EGpuDrivenDrawShaderType::DrawVertex:
		return ::Maho::IsAxisConsumed(std::span<const ::Maho::FAxisUsageEntry>(KDrawVertexAxes), AxisIndex);
	case EGpuDrivenDrawShaderType::DrawFragment:
		return ::Maho::IsAxisConsumed(std::span<const ::Maho::FAxisUsageEntry>(KDrawFragmentAxes), AxisIndex);
	case EGpuDrivenDrawShaderType::DepthOnlyVertex:
		return ::Maho::IsAxisConsumed(std::span<const ::Maho::FAxisUsageEntry>(KDepthOnlyVertexAxes),
			AxisIndex);
	case EGpuDrivenDrawShaderType::Count:
		break;
	}
	return false;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The resolution: defines, layout, pipeline state, packed key
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The maximum number of `#define` entries the family can emit (18 today: the 18-line ladder).
inline constexpr std::uint32_t KGpuDrivenDrawMaxDefines = 24u;

/// @brief The longest define NAME the family emits (`GD_VOXEL_SDF_CASCADE_COUNT` is 26 characters).
inline constexpr std::uint32_t KGpuDrivenDrawMaxDefineNameBytes = 32u;

/// @brief The longest define VALUE the family emits (`12` -- a sampled binding -- is 2 characters).
inline constexpr std::uint32_t KGpuDrivenDrawMaxDefineValueBytes = 8u;

/// @brief ONE `#define` of a permutation: two inline tokens, no `std::string`, no lifetime question.
///
/// The value is a TOKEN, not an integer: the layout derives it, and a consumer that needs the number reads
/// `Layout`. Storing the printed form is what makes "the emitted text" and "the resolution" the same fact
/// instead of two computations that could disagree by a digit.
struct FGpuDrivenDrawDefineEntry
{
	/// @brief The macro name (`GD_GI_BINDING`), NUL-free and valid for `[0, NameLength)`.
	std::array<char, KGpuDrivenDrawMaxDefineNameBytes> Name{};

	/// @brief The replacement token (`5`), EMPTY (`ValueLength == 0`) for a bare `#define NAME`.
	std::array<char, KGpuDrivenDrawMaxDefineValueBytes> Value{};

	/// @brief How many bytes of `Name` the entry uses.
	std::uint8_t NameLength = 0u;

	/// @brief How many bytes of `Value` the entry uses (0 = a bare define).
	std::uint8_t ValueLength = 0u;

	[[nodiscard]] constexpr std::string_view GetName() const noexcept
	{
		return std::string_view(Name.data(), static_cast<std::size_t>(NameLength));
	}

	[[nodiscard]] constexpr std::string_view GetValue() const noexcept
	{
		return std::string_view(Value.data(), static_cast<std::size_t>(ValueLength));
	}
};

/// @brief The whole ordered define list of one permutation (emission order, NOT lexicographic).
struct FGpuDrivenDrawDefineSet
{
	/// @brief The entries, in the order their `#define` lines are emitted.
	std::array<FGpuDrivenDrawDefineEntry, KGpuDrivenDrawMaxDefines> Entries{};

	/// @brief How many entries `Entries` holds (`0` for a variant that emits none).
	std::uint8_t Count = 0u;

	[[nodiscard]] constexpr std::span<const FGpuDrivenDrawDefineEntry> GetEntries() const noexcept
	{
		return std::span<const FGpuDrivenDrawDefineEntry>(Entries.data(),
			static_cast<std::size_t>(Count));
	}
};

/// @brief The descriptor-set shape of one variant: the three counts AND every optional resource's slot.
///
/// TWO SLOT SPACES, and they are never mixed:
///   * the `...UniformSlot` fields are ABSOLUTE Set 0 uniform bindings (`0..KMaxUniformBindings-1`);
///   * the `...RelativeSlot` fields are Set 0 SANPLED slots relative to the group base
///     (`KMaxUniformBindings`), because `IRHICommandList::BindSampledTexture` takes the RELATIVE slot;
///   * `GiTextureAbsoluteBinding` is the one value a `#define` needs (the GLSL `binding =` is absolute).
struct FGpuDrivenDrawLayout
{
	/// @brief How many Set 0 uniform-buffer slots the pipeline declares.
	std::uint32_t UniformBindingCount = 0u;

	/// @brief How many Set 0 sampled-texture slots the pipeline declares (relative `0..7`).
	std::uint32_t SampledTextureBindingCount = 0u;

	/// @brief How many Set 0 storage-buffer slots the pipeline declares (relative `0..7`).
	std::uint32_t StorageBufferBindingCount = 0u;

	/// @brief ABSOLUTE uniform slot of the cascade block (only meaningful with `ShadowAtlas == CascadeAtlas`).
	std::uint32_t ShadowAtlasUniformSlot = 0u;

	/// @brief ABSOLUTE uniform slot of the environment block.
	std::uint32_t EnvironmentUniformSlot = 0u;

	/// @brief ABSOLUTE uniform slot of the SurfaceCache GI block.
	std::uint32_t GiUniformSlot = 0u;

	/// @brief RELATIVE sampled slot of the first GI atlas (the radiance one; depth is `+1`).
	std::uint32_t GiTextureRelativeSlot = 0u;

	/// @brief ABSOLUTE sampled BINDING of the first GI atlas (`GD_GI_TEX_BINDING`).
	std::uint32_t GiTextureAbsoluteBinding = 0u;

	/// @brief ABSOLUTE uniform slot of the VSM projection block.
	std::uint32_t VsmUniformSlot = 0u;

	/// @brief RELATIVE sampled slot of the VSM physical pool.
	std::uint32_t VsmPoolRelativeSlot = 0u;

	/// @brief RELATIVE sampled slot of the SPG atlas (the reflection colour is `+1`).
	std::uint32_t IndirectFirstRelativeSlot = 0u;

	/// @brief RELATIVE sampled slot of the first VoxelSDF clipmap cascade.
	std::uint32_t VoxelSdfFirstRelativeSlot = 0u;

	/// @brief How many clipmap cascades actually fit this variant's sampled budget (`0` = channel disarmed).
	std::uint32_t VoxelSdfCascadeCount = 0u;

	/// @brief `true` when the pipeline declares the GLOBAL Set 1 bindless material set.
	bool bBindlessSet1 = false;
};

/// @brief The compiled pipeline state one variant implies (the PSO's two blend / depth decisions).
struct FGpuDrivenDrawPipelineState
{
	/// @brief The colour-blend recipe the colour attachment compiles in.
	ERHIBlendModeType BlendMode = ERHIBlendModeType::Opaque;

	/// @brief The depth compare op (Reverse-Z: `Greater`; a standard cascade: `LessOrEqual`).
	ERHICompareOp DepthCompareOp = ERHICompareOp::Greater;

	/// @brief `true` when the variant WANTS depth writes (a blended bucket does not).
	///
	/// A pipeline without a depth attachment must still AND this with "there is a depth format" -- the
	/// attachment is data, not an axis, so it cannot be part of the verdict.
	bool bDepthWrite = true;

	/// @brief `true` when the constant + slope depth bias is compiled in.
	bool bDepthBias = false;
};

/// @brief THE verdict for ONE `(shader type, axes, platform)`: everything a consumer needs, nothing else.
struct FGpuDrivenDrawResolution
{
	/// @brief The verdict (see `EVariantLegalityType`).
	::Maho::EVariantLegalityType Legality = ::Maho::EVariantLegalityType::IllegalByDesign;

	/// @brief Why (a STATIC string; empty for `Legal`). A count is never enough to debug a missing variant.
	std::string_view Reason{};

	/// @brief The axes this resolution describes (normalised: the caller's values, unmodified).
	FGpuDrivenDrawAxes Axes{};

	/// @brief The `#define` list, in emission order.
	FGpuDrivenDrawDefineSet Defines{};

	/// @brief The descriptor-set shape.
	FGpuDrivenDrawLayout Layout{};

	/// @brief The compiled pipeline state.
	FGpuDrivenDrawPipelineState PipelineState{};

	/// @brief The PSO cache key's ONLY variant field (`std::uint32_t`, padding-free, a bijection).
	std::uint32_t PackedAxes = 0u;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The layout / state rules -- the ONLY copy of the slot arithmetic
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// This block is the pre-M2-A `GPUDrivenInternal.h` helpers (`GPUDrivenEnvironmentBinding`,
// `GPUDrivenGiUniformSlot`, `GPUDrivenVsmUniformSlot`, `GPUDrivenVsmPoolSlot`,
// `GPUDrivenIndirectTextureSlot`, `GPUDrivenVoxelSdfTextureSlot`, `GPUDrivenVoxelSdfCascadeCapacity`)
// folded into ONE function that only `ResolveGpuDrivenDrawVariant` calls. The formulas are copied
// verbatim -- including the `+ 2` for the GI pair, which is TWO sampled slots, not one: getting that wrong
// aliases a `sampler3D` with a `sampler2D` (VUID-vkCmdDrawIndexedIndirectCount-viewType-07752).

/// @brief How many VoxelSDF clipmap cascades the family can be built for.
///
/// `KGPUDrivenVoxelSdfCascadeCount` in `IGPUDriven.h` is the same number, pinned by a `static_assert` in
/// `GPUDrivenInternal.h` (this header stays free of that include so a cook can use it without the plugin's
/// service ABI).
inline constexpr std::uint32_t KGpuDrivenDrawVoxelSdfMaxCascades = 4u;

/// @brief The set of values that make one axis "on" -- the ONE place that decides it.
[[nodiscard]] constexpr bool IsGpuDrivenGiArmed(const FGpuDrivenDrawAxes& Axes) noexcept
{
	return Axes.IndirectDiffuse != EGpuDrivenDrawGiType::Off;
}

/// @brief Computes the descriptor-set layout of `Axes` (`ResolveGpuDrivenDrawVariant`'s only caller).
[[nodiscard]] constexpr FGpuDrivenDrawLayout ComputeGpuDrivenDrawLayout(
	const FGpuDrivenDrawAxes& Axes) noexcept
{
	const bool bCsm      = Axes.ShadowAtlas == EGpuDrivenDrawShadowAtlasType::CascadeAtlas;
	const bool bEnv      = Axes.Environment == EGpuDrivenDrawEnvironmentType::Physical;
	const bool bGi       = IsGpuDrivenGiArmed(Axes);
	const bool bVsm      = Axes.SunShadow != EGpuDrivenDrawSunShadowType::Off;
	const bool bIndirect = Axes.IndirectSpecular != EGpuDrivenDrawSpecularType::Off;
	const bool bTable    = Axes.LocalLightMode != EGpuDrivenDrawLocalLightType::None;
	const bool bFroxel   = Axes.LocalLightMode == EGpuDrivenDrawLocalLightType::FroxelGrid;
	const bool bAo       = Axes.AmbientOcclusion != EGpuDrivenDrawAoType::Off;

	FGpuDrivenDrawLayout Layout{};

	// The uniform order is the fixed one the fragment `#define`s name: cascade (`0`), environment, GI, VSM.
	Layout.ShadowAtlasUniformSlot = 0u;
	Layout.EnvironmentUniformSlot = bCsm ? 1u : 0u;
	Layout.GiUniformSlot = (bCsm ? 1u : 0u) + (bEnv ? 1u : 0u);
	Layout.VsmUniformSlot = (bCsm ? 1u : 0u) + (bEnv ? 1u : 0u) + (bGi ? 1u : 0u);

	// The sampled order: cascade atlas (`0`), the GI pair (`1`/`2`), the VSM pool, the SPG pair, the
	// clipmaps. The GI pair claims TWO slots (`+ 2`), which is why the offsets past it are `+ 2`/`+ 1`.
	Layout.VsmPoolRelativeSlot = (bCsm ? 1u : 0u) + (bGi ? 2u : 0u);
	Layout.GiTextureRelativeSlot = bCsm ? 1u : 0u;
	Layout.GiTextureAbsoluteBinding = KMaxUniformBindings + Layout.GiTextureRelativeSlot;
	Layout.IndirectFirstRelativeSlot = bVsm ? (Layout.VsmPoolRelativeSlot + 1u) : ((bCsm ? 1u : 0u) + 2u);
	Layout.VoxelSdfFirstRelativeSlot = Layout.IndirectFirstRelativeSlot + (bIndirect ? 2u : 0u);

	const std::uint32_t VoxelCapacity = (Layout.VoxelSdfFirstRelativeSlot < KMaxSampledTextureBindings)
		? (KMaxSampledTextureBindings - Layout.VoxelSdfFirstRelativeSlot)
		: 0u;
	Layout.VoxelSdfCascadeCount = bAo
		? ((KGpuDrivenDrawVoxelSdfMaxCascades < VoxelCapacity) ? KGpuDrivenDrawVoxelSdfMaxCascades
															  : VoxelCapacity)
		: 0u;

	// The counts, in the SAME order the pre-M2-A `EnsureDrawPipeline` computed them (each optional channel
	// may RAISE a count, and GI/VSM overwrite the uniform count with their own derived slot + 1).
	Layout.UniformBindingCount        = 0u;
	Layout.SampledTextureBindingCount = 0u;
	Layout.StorageBufferBindingCount  = 3u; // instance / mesh-range / material
	if (bCsm)
	{
		Layout.UniformBindingCount        = 1u; // the cascade block at slot 0
		Layout.SampledTextureBindingCount = 1u; // the atlas at relative slot 0
	}
	if (bEnv)
	{
		Layout.UniformBindingCount += 1u;
	}
	if (bTable)
	{
		Layout.StorageBufferBindingCount = 4u; // binding 15
	}
	if (bFroxel)
	{
		Layout.StorageBufferBindingCount = 5u; // binding 16
	}
	if (bGi)
	{
		Layout.StorageBufferBindingCount  = 7u; // 12..18
		Layout.UniformBindingCount        = Layout.GiUniformSlot + 1u;
		Layout.SampledTextureBindingCount = (bCsm ? 1u : 0u) + 2u;
	}
	if (bVsm)
	{
		Layout.StorageBufferBindingCount  = 8u; // 12..19
		Layout.UniformBindingCount        = Layout.VsmUniformSlot + 1u;
		Layout.SampledTextureBindingCount = Layout.VsmPoolRelativeSlot + 1u;
	}
	if (bIndirect)
	{
		const std::uint32_t Required = Layout.IndirectFirstRelativeSlot + 2u;
		Layout.SampledTextureBindingCount =
			(Layout.SampledTextureBindingCount < Required) ? Required : Layout.SampledTextureBindingCount;
	}
	if (bAo && Layout.VoxelSdfCascadeCount > 0u)
	{
		const std::uint32_t Required = Layout.VoxelSdfFirstRelativeSlot + Layout.VoxelSdfCascadeCount;
		Layout.SampledTextureBindingCount =
			(Layout.SampledTextureBindingCount < Required) ? Required : Layout.SampledTextureBindingCount;
	}

	// P2.1b: the Set 1 bindless table is a COLOUR fragment feature. A depth-only pipeline has no fragment
	// stage to sample it, so declaring Set 1 there would be an unused descriptor set.
	Layout.bBindlessSet1 = (Axes.BindlessMaterials == EGpuDrivenDrawBindlessType::On)
		&& (Axes.Pass == EGpuDrivenDrawPassType::Color);
	return Layout;
}

/// @brief Computes the compiled pipeline state of `Axes`.
[[nodiscard]] constexpr FGpuDrivenDrawPipelineState ComputeGpuDrivenDrawPipelineState(
	const FGpuDrivenDrawAxes& Axes) noexcept
{
	FGpuDrivenDrawPipelineState State{};
	// The FOUR buckets' recipes are the four `ERHIBlendModeType` values the renderer already ships.
	switch (Axes.BlendMode)
	{
	case EGpuDrivenDrawBlendType::Opaque:        State.BlendMode = ERHIBlendModeType::Opaque; break;
	case EGpuDrivenDrawBlendType::Alpha:         State.BlendMode = ERHIBlendModeType::AlphaBlend; break;
	case EGpuDrivenDrawBlendType::Additive:      State.BlendMode = ERHIBlendModeType::Additive; break;
	case EGpuDrivenDrawBlendType::Premultiplied: State.BlendMode = ERHIBlendModeType::PremultipliedAlpha;
		break;
	case EGpuDrivenDrawBlendType::Count:         State.BlendMode = ERHIBlendModeType::Opaque; break;
	}
	// "test yes, write no" is the standard transparent contract: the bucket is still tested against the
	// depth buffer (a window behind a wall stays hidden) but never writes it.
	State.bDepthWrite = (Axes.BlendMode == EGpuDrivenDrawBlendType::Opaque);
	// Reverse-Z: near == 1.0, far == 0.0, so the closer fragment (greater depth) wins. A caller that
	// rasterises a STANDARD `[0,1]` orthographic light matrix asks for the opposite convention.
	//
	// `GreaterOrEqual`, NEVER `Greater`: this is UE's `CF_DepthNearOrEqual`, the compare the base pass is
	// pinned to for the whole Reverse-Z era (`BasePassRendering.cpp`'s depth-stencil state, i.e.
	// `VK_COMPARE_OP_GREATER_OR_EQUAL`). The reason is a DEPTH PREPASS contract, and this engine now has
	// one: `GPUDriven.DepthPrepass` rasterises bucket 0 with the SAME `pc.uViewProj * World` this colour
	// pass interpolates (both stages declare `invariant gl_Position`), so for every opaque fragment the
	// value already in `Scene3DDepth` is the fragment's OWN depth. A strict `>` then evaluates `z > z`,
	// which is FALSE everywhere: the hardware depth test discarded 100% of the opaque scene (11 069
	// meshes in the factory level) while the sky, the blended fixtures and the `DepthTest=false` decals
	// still drew -- i.e. exactly the "everything is black except the decals" frame. `>=` keeps the
	// ordering `Greater` had (a fragment behind the stored one still fails `z >= z_stored`) and adds the
	// one case a prepass makes legal: the fragment that AUTHORED the depth it is tested against.
	State.DepthCompareOp = (Axes.DepthConvention == EGpuDrivenDrawDepthType::Standard)
		? ERHICompareOp::LessOrEqual
		: ERHICompareOp::GreaterOrEqual;
	// A shadow caster is seen from the LIGHT: without the constant + slope bias the caster z-fights itself.
	State.bDepthBias = (Axes.DepthBias == EGpuDrivenDrawBiasType::On);
	return State;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) The legality verdict (C1: ONE function; C2: a reason for every refusal)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// The rules are EXACTLY the dependencies the pre-M2-A code already assumed -- the call sites used to
// express them as `& = ~bit` corrections AFTER the fact, which is why a variant could be armed and then
// silently disarmed in a different place. They are re-stated here once, positively.

/// @brief The reasons, as STATIC strings (a `std::string` here would allocate per resolve).
namespace DrawVariantReasons
{
inline constexpr std::string_view KEnvironmentRequired =
	"LocalLights / IndirectDiffuse / AmbientOcclusion / SunShadow need Environment == Physical: they all "
	"modulate the physical environment block";
inline constexpr std::string_view KSurfaceCacheNeedsColor =
	"IndirectDiffuse == SurfaceCache needs a COLOUR pass and a physical Environment";
inline constexpr std::string_view KSpecularNeedsDiffuse =
	"IndirectSpecular == ScreenProbe needs IndirectDiffuse: the two radiance sources share one shading arm";
inline constexpr std::string_view KAoNeedsColor =
	"AmbientOcclusion == VoxelSdf modulates the colour stage's sky term, so it needs a colour pass and a "
	"physical Environment";
inline constexpr std::string_view KVsmNeedsColor =
	"SunShadow == VirtualShadowMap replaces the colour stage's sun term, so it needs a colour pass and a "
	"physical Environment";
inline constexpr std::string_view KAtlasNeedsColor = "ShadowAtlas == CascadeAtlas is a colour-pass channel";
inline constexpr std::string_view KBlendNeedsColor =
	"a non-Opaque BlendMode belongs to a colour bucket: a depth-only PSO has no blend state";
inline constexpr std::string_view KDepthOnlyPinsStreams =
	"PassType == DepthOnly binds ONE position stream, declares no fragment stage and no Set 1 table: "
	"BlendMode must be Opaque, VertexStreams Pnu and BindlessMaterials Off";
inline constexpr std::string_view KTypeNeedsColorPass =
	"DrawVertex / DrawFragment are the COLOUR stages: their PassType axis value must be Color";
inline constexpr std::string_view KTypeNeedsDepthOnlyPass =
	"DepthOnlyVertex is the depth-only stage: its PassType axis value must be DepthOnly";
inline constexpr std::string_view KUnknownShaderType = "no resolver for this shader type";
inline constexpr std::string_view KBindlessNeedsVulkan12 =
	"BindlessMaterials == On needs `RuntimeDescriptorArray` / non-uniform indexing, i.e. Vulkan12";
inline constexpr std::string_view KUniformSlotsExhausted =
	"the derived layout does not fit KMaxUniformBindings";
inline constexpr std::string_view KSampledSlotsExhausted =
	"the derived layout does not fit KMaxSampledTextureBindings";
inline constexpr std::string_view KStorageSlotsExhausted =
	"the derived layout does not fit KMaxStorageBufferBindings";
inline constexpr std::string_view KVoxelSdfNoCascade =
	"AmbientOcclusion == VoxelSdf found no free Set 0 sampled slot for even ONE clipmap cascade";
} // namespace DrawVariantReasons

/// @brief Whether a shader TYPE and the `PassType` axis agree (the one rule that needs both).
[[nodiscard]] constexpr bool IsGpuDrivenDrawTypeCompatible(EGpuDrivenDrawShaderType Type,
	EGpuDrivenDrawPassType Pass) noexcept
{
	switch (Type)
	{
	case EGpuDrivenDrawShaderType::DrawVertex:
	case EGpuDrivenDrawShaderType::DrawFragment:
		return Pass == EGpuDrivenDrawPassType::Color;
	case EGpuDrivenDrawShaderType::DepthOnlyVertex:
		return Pass == EGpuDrivenDrawPassType::DepthOnly;
	case EGpuDrivenDrawShaderType::Count:
		break;
	}
	return false;
}

/// @brief The type-INDEPENDENT verdict: the dependency rules plus the platform / slot-budget checks.
///
/// Split out so the enum-baed family gate (`ClassifyGpuDrivenDrawValues`) and the resolver answer the
/// SAME rules; only the "type vs PassType" check belongs to the resolver, because only it knows the type.
[[nodiscard]] constexpr ::Maho::EVariantLegalityType ClassifyGpuDrivenDrawAxes(
	const FGpuDrivenDrawAxes& Axes, std::string_view& OutReason, EShaderPlatformType Platform,
	const FGpuDrivenDrawLayout& Layout) noexcept
{
	OutReason = {};
	const bool bPhysicalEnv = Axes.Environment == EGpuDrivenDrawEnvironmentType::Physical;
	const bool bColorPass   = Axes.Pass == EGpuDrivenDrawPassType::Color;

	if (!Axes.IsInRange())
	{
		OutReason = DrawVariantReasons::KUnknownShaderType;
		return ::Maho::EVariantLegalityType::IllegalByDesign;
	}
	// 1) Every "physical" channel needs the environment block it modulates.
	if ((Axes.LocalLightMode != EGpuDrivenDrawLocalLightType::None
			|| IsGpuDrivenGiArmed(Axes)
			|| Axes.AmbientOcclusion != EGpuDrivenDrawAoType::Off
			|| Axes.SunShadow != EGpuDrivenDrawSunShadowType::Off)
		&& !bPhysicalEnv)
	{
		OutReason = DrawVariantReasons::KEnvironmentRequired;
		return ::Maho::EVariantLegalityType::IllegalByDesign;
	}
	// 2) The indirect diffuse channel is a colour-only channel.
	if (IsGpuDrivenGiArmed(Axes) && !bColorPass)
	{
		OutReason = DrawVariantReasons::KSurfaceCacheNeedsColor;
		return ::Maho::EVariantLegalityType::IllegalByDesign;
	}
	// 3) The specular pair rides the SAME shading arm as the diffuse one.
	if (Axes.IndirectSpecular != EGpuDrivenDrawSpecularType::Off && !IsGpuDrivenGiArmed(Axes))
	{
		OutReason = DrawVariantReasons::KSpecularNeedsDiffuse;
		return ::Maho::EVariantLegalityType::IllegalByDesign;
	}
	// 4) DFAO / VSM / the cascade atlas are colour-only receiver channels.
	if (Axes.AmbientOcclusion != EGpuDrivenDrawAoType::Off && !bColorPass)
	{
		OutReason = DrawVariantReasons::KAoNeedsColor;
		return ::Maho::EVariantLegalityType::IllegalByDesign;
	}
	if (Axes.SunShadow != EGpuDrivenDrawSunShadowType::Off && !bColorPass)
	{
		OutReason = DrawVariantReasons::KVsmNeedsColor;
		return ::Maho::EVariantLegalityType::IllegalByDesign;
	}
	if (Axes.ShadowAtlas != EGpuDrivenDrawShadowAtlasType::Off && !bColorPass)
	{
		OutReason = DrawVariantReasons::KAtlasNeedsColor;
		return ::Maho::EVariantLegalityType::IllegalByDesign;
	}
	// 5) A blended bucket is a colour bucket.
	if (Axes.BlendMode != EGpuDrivenDrawBlendType::Opaque && !bColorPass)
	{
		OutReason = DrawVariantReasons::KBlendNeedsColor;
		return ::Maho::EVariantLegalityType::IllegalByDesign;
	}
	// 6) What a depth-only pipeline structurally cannot express.
	if (!bColorPass)
	{
		if (Axes.BlendMode != EGpuDrivenDrawBlendType::Opaque
			|| Axes.VertexStreams != EGpuDrivenDrawStreamsType::PositionNormalUv0
			|| Axes.BindlessMaterials != EGpuDrivenDrawBindlessType::Off)
		{
			OutReason = DrawVariantReasons::KDepthOnlyPinsStreams;
			return ::Maho::EVariantLegalityType::IllegalByDesign;
		}
	}
	// 7) Platform capabilities (C9: a platform fact is part of the verdict, not a silent fallback).
	if (Axes.BindlessMaterials == EGpuDrivenDrawBindlessType::On && Platform == EShaderPlatformType::Vulkan11)
	{
		OutReason = DrawVariantReasons::KBindlessNeedsVulkan12;
		return ::Maho::EVariantLegalityType::IllegalOnPlatform;
	}
	// 8) The derived layout has to fit the Set 0 groups `IRHI` guarantees.
	if (Layout.UniformBindingCount > KMaxUniformBindings)
	{
		OutReason = DrawVariantReasons::KUniformSlotsExhausted;
		return ::Maho::EVariantLegalityType::IllegalOnPlatform;
	}
	if (Layout.SampledTextureBindingCount > KMaxSampledTextureBindings)
	{
		OutReason = DrawVariantReasons::KSampledSlotsExhausted;
		return ::Maho::EVariantLegalityType::IllegalOnPlatform;
	}
	if (Layout.StorageBufferBindingCount > KMaxStorageBufferBindings)
	{
		OutReason = DrawVariantReasons::KStorageSlotsExhausted;
		return ::Maho::EVariantLegalityType::IllegalOnPlatform;
	}
	if (Axes.AmbientOcclusion != EGpuDrivenDrawAoType::Off && Layout.VoxelSdfCascadeCount == 0u)
	{
		OutReason = DrawVariantReasons::KVoxelSdfNoCascade;
		return ::Maho::EVariantLegalityType::IllegalOnPlatform;
	}
	return ::Maho::EVariantLegalityType::Legal;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 7) The define list -- emission order frozen (the pre-M2-A append order, byte for byte)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Appends ONE define to `Out` (bounds-checked; a full set is a compile-time-sized impossibility).
[[nodiscard]] constexpr bool AppendGpuDrivenDefine(FGpuDrivenDrawDefineSet& Out, std::string_view Name,
	std::string_view Value) noexcept
{
	if (Out.Count >= KGpuDrivenDrawMaxDefines || Name.empty()
		|| Name.size() > KGpuDrivenDrawMaxDefineNameBytes
		|| Value.size() > KGpuDrivenDrawMaxDefineValueBytes)
	{
		return false;
	}
	FGpuDrivenDrawDefineEntry& Entry = Out.Entries[Out.Count];
	for (std::size_t Index = 0u; Index < Name.size(); ++Index)
	{
		Entry.Name[Index] = Name[Index];
	}
	Entry.NameLength = static_cast<std::uint8_t>(Name.size());
	for (std::size_t Index = 0u; Index < Value.size(); ++Index)
	{
		Entry.Value[Index] = Value[Index];
	}
	Entry.ValueLength = static_cast<std::uint8_t>(Value.size());
	++Out.Count;
	return true;
}

/// @brief Appends a DECIMAL value as a define (every numeric value this family emits is a slot / a count).
[[nodiscard]] constexpr bool AppendGpuDrivenDefine(FGpuDrivenDrawDefineSet& Out, std::string_view Name,
	std::uint32_t Value) noexcept
{
	char          Digits[KGpuDrivenDrawMaxDefineValueBytes] = {};
	std::uint32_t Length                                    = 0u;
	if (Value == 0u)
	{
		Digits[Length++] = '0';
	}
	else
	{
		char Reversed[KGpuDrivenDrawMaxDefineValueBytes] = {};
		while (Value != 0u && Length < KGpuDrivenDrawMaxDefineValueBytes)
		{
			Reversed[Length++] = static_cast<char>(static_cast<std::uint32_t>('0') + (Value % 10u));
			Value /= 10u;
		}
		for (std::uint32_t Index = 0u; Index < Length; ++Index)
		{
			Digits[Index] = Reversed[Length - 1u - Index];
		}
	}
	return AppendGpuDrivenDefine(Out, Name,
		std::string_view(Digits, static_cast<std::size_t>(Length)));
}

/// @brief The numeric form of one define value (`0..4294967295`), for a caller that needs the integer.
[[nodiscard]] constexpr std::uint32_t ParseGpuDrivenDefineValue(const FGpuDrivenDrawDefineEntry& Entry) noexcept
{
	std::uint32_t Value = 0u;
	for (const char Digit : Entry.GetValue())
	{
		if (Digit < '0' || Digit > '9')
		{
			return 0u;
		}
		Value = Value * 10u + static_cast<std::uint32_t>(Digit - '0');
	}
	return Value;
}

/// @brief Emits the define list of one permutation, in the frozen emission order.
///
/// The order is the pre-M2-A `BuildDrawFragmentShaderSource` append order (plan appendix A.1), NOT
/// lexicographic: `GD_SURFACE_CACHE_GI` must precede the two values it parameterises, the two vertex
/// stream defines sit between the GI group and the VSM group (they are shared with the vertex stage), and
/// the VoxelSDF group is last because its slot depends on every group before it.
///
/// A `DrawVertex` permutation emits ONLY the two stream defines (it has no other input), and a
/// `DepthOnlyVertex` permutation emits NONE (the depth-only stage is `#version` + body, nothing else).
[[nodiscard]] constexpr FGpuDrivenDrawDefineSet EmitGpuDrivenDrawDefines(EGpuDrivenDrawShaderType Type,
	const FGpuDrivenDrawAxes& Axes, const FGpuDrivenDrawLayout& Layout) noexcept
{
	FGpuDrivenDrawDefineSet Out{};
	const bool bTangent = Axes.VertexStreams == EGpuDrivenDrawStreamsType::Tangent
		|| Axes.VertexStreams == EGpuDrivenDrawStreamsType::TangentColor;
	const bool bColor = Axes.VertexStreams == EGpuDrivenDrawStreamsType::Color
		|| Axes.VertexStreams == EGpuDrivenDrawStreamsType::TangentColor;

	if (Type == EGpuDrivenDrawShaderType::DepthOnlyVertex)
	{
		return Out;
	}
	if (Type == EGpuDrivenDrawShaderType::DrawVertex)
	{
		if (bTangent)
		{
			(void)AppendGpuDrivenDefine(Out, "GD_VERTEX_TANGENT", std::string_view("1"));
		}
		if (bColor)
		{
			(void)AppendGpuDrivenDefine(Out, "GD_VERTEX_COLOR", std::string_view("1"));
		}
		return Out;
	}

	// 1) OutputSpace.
	if (Axes.Output == EGpuDrivenDrawOutputType::LinearHdr)
	{
		(void)AppendGpuDrivenDefine(Out, "GD_LINEAR_OUTPUT", std::string_view("1"));
	}
	// 2) Environment.
	if (Axes.Environment == EGpuDrivenDrawEnvironmentType::Physical)
	{
		(void)AppendGpuDrivenDefine(Out, "GD_ENVIRONMENT", std::string_view("1"));
	}
	// 3-4) The local-light table, then the froxel grid that indexes it.
	if (Axes.LocalLightMode != EGpuDrivenDrawLocalLightType::None)
	{
		(void)AppendGpuDrivenDefine(Out, "GD_CLUSTERED_LIGHTS", std::string_view("1"));
	}
	if (Axes.LocalLightMode == EGpuDrivenDrawLocalLightType::FroxelGrid)
	{
		(void)AppendGpuDrivenDefine(Out, "GD_FROXEL_LIGHT_GRID", std::string_view("1"));
	}
	// 5) The cascade atlas.
	if (Axes.ShadowAtlas != EGpuDrivenDrawShadowAtlasType::Off)
	{
		(void)AppendGpuDrivenDefine(Out, "GD_CSM_SHADOW", std::string_view("1"));
	}
	// 6-8) The SurfaceCache group: the switch, the ABSOLUTE sampled binding of its two atlases, and the
	//      ABSOLUTE uniform slot of its block (which follows the cascade and the environment blocks).
	if (IsGpuDrivenGiArmed(Axes))
	{
		(void)AppendGpuDrivenDefine(Out, "GD_SURFACE_CACHE_GI", std::string_view("1"));
		(void)AppendGpuDrivenDefine(Out, "GD_GI_TEX_BINDING", Layout.GiTextureAbsoluteBinding);
		(void)AppendGpuDrivenDefine(Out, "GD_GI_BINDING", Layout.GiUniformSlot);
	}
	// 9-10) The two stream defines (BOTH stages declare the same interface for a variant).
	if (bTangent)
	{
		(void)AppendGpuDrivenDefine(Out, "GD_VERTEX_TANGENT", std::string_view("1"));
	}
	if (bColor)
	{
		(void)AppendGpuDrivenDefine(Out, "GD_VERTEX_COLOR", std::string_view("1"));
	}
	// 11-13) The virtual shadow map: the switch, the block's uniform slot, the pool's absolute binding.
	if (Axes.SunShadow != EGpuDrivenDrawSunShadowType::Off)
	{
		(void)AppendGpuDrivenDefine(Out, "GD_VIRTUAL_SHADOW_MAP", std::string_view("1"));
		(void)AppendGpuDrivenDefine(Out, "GD_VSM_BINDING", Layout.VsmUniformSlot);
		(void)AppendGpuDrivenDefine(Out, "GD_VSM_POOL_BINDING",
			KMaxUniformBindings + Layout.VsmPoolRelativeSlot);
	}
	// 14-15) The screen-probe + hybrid-reflection pair.
	if (Axes.IndirectSpecular != EGpuDrivenDrawSpecularType::Off)
	{
		(void)AppendGpuDrivenDefine(Out, "GD_INDIRECT_LIGHTING", std::string_view("1"));
		(void)AppendGpuDrivenDefine(Out, "GD_INDIRECT_TEX_BINDING",
			KMaxUniformBindings + Layout.IndirectFirstRelativeSlot);
	}
	// 16-18) The VoxelSDF clipmaps. The group is emitted only when at least ONE cascade fits: a count of 0
	//         is "the channel does not fit", which is exactly when the pre-M2-A builder emitted nothing.
	if (Axes.AmbientOcclusion != EGpuDrivenDrawAoType::Off && Layout.VoxelSdfCascadeCount > 0u)
	{
		(void)AppendGpuDrivenDefine(Out, "GD_VOXEL_SDF_AO", std::string_view("1"));
		(void)AppendGpuDrivenDefine(Out, "GD_VOXEL_SDF_TEX_BINDING",
			KMaxUniformBindings + Layout.VoxelSdfFirstRelativeSlot);
		(void)AppendGpuDrivenDefine(Out, "GD_VOXEL_SDF_CASCADE_COUNT", Layout.VoxelSdfCascadeCount);
	}
	return Out;
}

/// @brief Renders one define set as GLSL text, EXACTLY as the pre-M2-A builders appended it.
///
/// `#define <Name>\n` for a bare define, `#define <Name> <Value>\n` otherwise -- the same shape
/// `Detail::AppendShaderProgramParts` writes, kept here so the fragment / decal stages (whose `#extension`
/// line must stay BEFORE the variant defines) emit the identical bytes. See the file header for why those
/// two stages cannot go through `Desc.Defines`.
inline void AppendGpuDrivenVariantDefines(const FGpuDrivenDrawDefineSet& Defines,
	std::string& Out)
{
	Out.reserve(Out.size() + (static_cast<std::size_t>(Defines.Count) * 40u));
	for (const FGpuDrivenDrawDefineEntry& Entry : Defines.GetEntries())
	{
		Out.append("#define ");
		Out.append(Entry.GetName());
		if (Entry.ValueLength > 0u)
		{
			Out.append(" ");
			Out.append(Entry.GetValue());
		}
		Out.append("\n");
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 8) THE resolver -- the only place a variant is decided
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief THE one pure resolver: `(shader type, axes, platform)` -> the complete verdict.
///
/// It is TOTAL: `Layout`, `PipelineState`, `Defines` and `PackedAxes` are always filled, so a diagnostic
/// (or a caller that resolves a PARTIAL axis record while it is still deciding) sees the slots it would
/// get even when `Legality != Legal`. The verdict is what a consumer gates on -- `EnsureDrawPipeline`
/// refuses to compile for anything other than `Legal`, so an illegal combination never emits a shader.
///
/// Purity is the contract, not a style choice: no cvar, no clock, no device, no handle, no cache. A cook
/// and the device therefore produce the same bytes for the same axes, which is what makes the offline
/// `ShaderLibrary.bin` list correct.
[[nodiscard]] inline FGpuDrivenDrawResolution ResolveGpuDrivenDrawVariant(EGpuDrivenDrawShaderType Type,
	const FGpuDrivenDrawAxes& Axes, EShaderPlatformType Platform) noexcept
{
	FGpuDrivenDrawResolution Resolution{};
	Resolution.Axes          = Axes;
	Resolution.PackedAxes    = PackGpuDrivenDrawAxes(Axes);
	Resolution.Layout        = ComputeGpuDrivenDrawLayout(Axes);
	Resolution.PipelineState = ComputeGpuDrivenDrawPipelineState(Axes);
	Resolution.Defines       = EmitGpuDrivenDrawDefines(Type, Axes, Resolution.Layout);

	if (Type == EGpuDrivenDrawShaderType::Count || !IsGpuDrivenDrawTypeCompatible(Type, Axes.Pass))
	{
		Resolution.Legality = ::Maho::EVariantLegalityType::IllegalByDesign;
		Resolution.Reason   = (Type == EGpuDrivenDrawShaderType::Count)
			? DrawVariantReasons::KUnknownShaderType
			: ((Type == EGpuDrivenDrawShaderType::DepthOnlyVertex) ? DrawVariantReasons::KTypeNeedsDepthOnlyPass
																  : DrawVariantReasons::KTypeNeedsColorPass);
		return Resolution;
	}

	Resolution.Legality = ClassifyGpuDrivenDrawAxes(Axes, Resolution.Reason, Platform, Resolution.Layout);
	return Resolution;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 9) The enumeration (cook / Sandbox share this ONE loop)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The family gate as the engine's `FVariantDomain::Classify` signature demands it.
///
/// It answers the TYPE-INDEPENDENT rules only (the type / `PassType` agreement is the resolver's job,
/// because only it is told the type). The platform is fixed to `Vulkan12` -- the strictest of the two --
/// so an axis combination this gate accepts can only be refused by the resolver for a real reason.
[[nodiscard]] inline ::Maho::EVariantLegalityType ClassifyGpuDrivenDrawValues(
	std::span<const std::uint32_t> Values, std::string_view& OutReason) noexcept
{
	const FGpuDrivenDrawAxes Axes = MakeGpuDrivenDrawAxes(Values);
	return ClassifyGpuDrivenDrawAxes(Axes, OutReason, EShaderPlatformType::Vulkan12,
		ComputeGpuDrivenDrawLayout(Axes));
}

/// @brief THE draw family's enumerable domain (a cook or a Python audit can name it).
inline constexpr ::Maho::FVariantDomain KGpuDrivenDrawDomain = {
	"GPUDriven.Draw",
	std::span<const ::Maho::FAxisDesc>(KGpuDrivenDrawAxes.data(), KGpuDrivenDrawAxes.size()),
	&ClassifyGpuDrivenDrawValues,
	0u, // no static upper bound: G8 is graded against the measured legal count (2400 behaviour combos)
};

/// @brief Enumerates `Type`'s domain in the ENGINE's mixed-radix order (axis 0 most significant).
///
/// The iteration itself is `EnumerateVariantDomain` (the engine's one enumerator), so a cook, a Sandbox
/// gate and a future `MahoShaderCook` walk the SAME sequence without a second loop to keep in sync.
///
/// @param Type     the shader type to resolve every candidate for.
/// @param Platform the SPIR-V target (a platform rule is part of the verdict).
/// @param OnCandidate `void(const FGpuDrivenDrawAxes&, const FGpuDrivenDrawResolution&)` -- called for
///        EVERY assignment, illegal ones included, exactly like the engine's enumerator: "how many
///        variants are illegal, and why" is a fact a coverage report needs.
/// @return how many assignments were examined (the whole domain, `98304` for the 14 axes).
template <typename FOnCandidate>
[[nodiscard]] inline std::uint64_t EnumerateGpuDrivenDrawVariants(EGpuDrivenDrawShaderType Type,
	EShaderPlatformType Platform, FOnCandidate&& OnCandidate)
{
	return ::Maho::EnumerateVariantDomain(KGpuDrivenDrawDomain,
		[Type, Platform, &OnCandidate](std::span<const std::uint32_t> Values,
			::Maho::EVariantLegalityType, std::string_view)
		{
			const FGpuDrivenDrawAxes       Axes       = MakeGpuDrivenDrawAxes(Values);
			const FGpuDrivenDrawResolution Resolution = ResolveGpuDrivenDrawVariant(Type, Axes, Platform);
			OnCandidate(Axes, Resolution);
		});
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 10) `GPUDriven.Decal`: the same primitive for the decal fragment stage's three switches
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// The decal family has THREE compile-time switches (`GD_DECAL_CSM_SHADOW`, `GD_DECAL_LOCAL_LIGHTS`,
// `GD_DECAL_MODULATE`) that used to be three `bool` parameters and three `Preamble.append` calls. They
// are three 2-value axes, i.e. 8 combinations, all legal -- the whole domain is compiled by the module.

/// @brief The decal family's axis ordinals.
enum class EGpuDrivenDecalAxisType : std::uint8_t
{
	CsmShadow = 0,
	LocalLights = 1,
	Modulate = 2,
	Count = 3,
};

/// @brief How many axes the decal family has.
inline constexpr std::uint32_t KGpuDrivenDecalAxisCount = 3u;

/// @brief THE decal axis table (`MakeAxisTable`: a malformed table does not compile).
inline constexpr auto KGpuDrivenDecalAxes =
	::Maho::MakeAxisTable(std::array<::Maho::FAxisDesc, KGpuDrivenDecalAxisCount>{ {
		{ 0u, "CsmShadow", 2u, false },
		{ 1u, "LocalLights", 2u, false },
		{ 2u, "Modulate", 2u, false },
	} });

/// @brief The decal fragment stage's usage table: all three axes are read (defines, layout and blend).
inline constexpr auto KDecalFragmentAxes =
	::Maho::MakeAxisUsageTable<KGpuDrivenDecalAxisCount>(std::array<::Maho::FAxisUsageEntry, 3>{ {
		{ 0u, ::Maho::EAxisUsageType::Consumed, {} },
		{ 1u, ::Maho::EAxisUsageType::Consumed, {} },
		{ 2u, ::Maho::EAxisUsageType::Consumed, {} },
	} });

/// @brief ONE assignment of the decal's three switches.
struct FGpuDrivenDecalAxes
{
	bool bCsmShadow   = false;
	bool bLocalLights = false;
	bool bModulate    = false;

	[[nodiscard]] constexpr bool operator==(const FGpuDrivenDecalAxes& Rhs) const noexcept
	{
		return bCsmShadow == Rhs.bCsmShadow && bLocalLights == Rhs.bLocalLights
			&& bModulate == Rhs.bModulate;
	}
};

/// @brief The decal's descriptor-set shape (the decal pass binds depth + optional atlas / light table).
struct FGpuDrivenDecalLayout
{
	std::uint32_t UniformBindingCount = 1u;
	std::uint32_t SampledTextureBindingCount = 1u;
	std::uint32_t StorageBufferBindingCount = 1u;
	std::uint32_t ShadowAtlasUniformSlot = 0u;
	std::uint32_t EnvironmentUniformSlot = 0u;
	std::uint32_t ShadowAtlasSampledSlot = 0u;
	std::uint32_t LocalLightStorageSlot = 0u;
	std::uint32_t SceneDepthSampledSlot = 0u;
};

/// @brief The decal's compiled pipeline state (a decal never tests or writes depth).
struct FGpuDrivenDecalPipelineState
{
	ERHIBlendModeType BlendMode = ERHIBlendModeType::AlphaBlend;
	bool bDepthTest = false;
	bool bDepthWrite = false;
};

/// @brief The decal's verdict.
struct FGpuDrivenDecalResolution
{
	::Maho::EVariantLegalityType Legality = ::Maho::EVariantLegalityType::IllegalByDesign;
	std::string_view Reason{};
	FGpuDrivenDecalAxes Axes{};
	FGpuDrivenDrawDefineSet Defines{};
	FGpuDrivenDecalLayout Layout{};
	FGpuDrivenDecalPipelineState PipelineState{};
	std::uint32_t PackedAxes = 0u;
};

/// @brief The ONE decal resolver.
///
/// @param Axes            the three switches (they are also the three axes).
/// @param Platform        the SPIR-V target (`Vulkan12`: Set 1 is not used by a decal, so both are legal).
/// @param DebugStageProbe the DEVELOPMENT-ONLY `MAHO_DECAL_DEBUG_STAGE` value (`0` = absent).
///
/// `DebugStageProbe` is NOT an axis: it is read from the environment, so it cannot be enumerated -- but it
/// IS part of the emitted text, so it travels through the resolver and stays in the ONE emission list
/// (the pre-M2-A builder appended it between the CSM and the local-light defines, and that position is
/// preserved verbatim).
[[nodiscard]] inline FGpuDrivenDecalResolution ResolveGpuDrivenDecalVariant(const FGpuDrivenDecalAxes& Axes,
	EShaderPlatformType Platform, std::int32_t DebugStageProbe = 0) noexcept
{
	(void)Platform; // A decal uses no Set 1 / no capability beyond the baseline: both targets are legal.
	FGpuDrivenDecalResolution Resolution{};
	Resolution.Axes = Axes;
	Resolution.PackedAxes = (Axes.bCsmShadow ? 1u : 0u) | (Axes.bLocalLights ? 2u : 0u)
		| (Axes.bModulate ? 4u : 0u);
	Resolution.Legality = ::Maho::EVariantLegalityType::Legal;

	// The define order is the pre-M2-A append order: CSM, the development probe, local lights, modulate.
	if (Axes.bCsmShadow)
	{
		(void)AppendGpuDrivenDefine(Resolution.Defines, "GD_DECAL_CSM_SHADOW", std::string_view("1"));
	}
	if (DebugStageProbe > 0)
	{
		(void)AppendGpuDrivenDefine(Resolution.Defines, "GD_DECAL_DEBUG_STAGE",
			static_cast<std::uint32_t>(DebugStageProbe));
	}
	if (Axes.bLocalLights)
	{
		(void)AppendGpuDrivenDefine(Resolution.Defines, "GD_DECAL_LOCAL_LIGHTS", std::string_view("1"));
	}
	if (Axes.bModulate)
	{
		(void)AppendGpuDrivenDefine(Resolution.Defines, "GD_DECAL_MODULATE", std::string_view("1"));
	}

	// The layout: the cascade block takes uniform slot 0 and pushes the environment to slot 1; the light
	// table is storage slot 1; the atlas is the second sampled slot (the scene depth is always slot 0).
	Resolution.Layout.ShadowAtlasUniformSlot   = 0u;
	Resolution.Layout.EnvironmentUniformSlot   = Axes.bCsmShadow ? 1u : 0u;
	Resolution.Layout.UniformBindingCount      = Axes.bCsmShadow ? 2u : 1u;
	Resolution.Layout.StorageBufferBindingCount = Axes.bLocalLights ? 2u : 1u;
	Resolution.Layout.SampledTextureBindingCount = Axes.bCsmShadow ? 2u : 1u;
	Resolution.Layout.SceneDepthSampledSlot    = 0u;
	Resolution.Layout.ShadowAtlasSampledSlot   = Axes.bCsmShadow ? 1u : 0u;
	Resolution.Layout.LocalLightStorageSlot    = 1u;

	// The state: UE's `BLEND_Modulate` multiplies the frame, straight alpha composites it. A decal never
	// tests or writes depth (it reconstructs the world position from the depth TEXTURE instead).
	Resolution.PipelineState.BlendMode  = Axes.bModulate ? ERHIBlendModeType::Modulate
														 : ERHIBlendModeType::AlphaBlend;
	Resolution.PipelineState.bDepthTest  = false;
	Resolution.PipelineState.bDepthWrite = false;
	return Resolution;
}

} // namespace Maho::GPUDriven
