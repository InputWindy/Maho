/// @file
/// @brief ACCEPTANCE SUITE for **M2-A / F4a** -- the `GPUDriven` DRAW family's declarative variant domain,
///        its ONE resolver, and the 16,384-bit-pattern reconciliation against the pre-migration builders.
///
/// Contract of this header (identical to every other `B*_...Tests.h`: it is INCLUDED, never compiled alone):
///   1. `Main.cpp` includes it AFTER the `Expect(bool, const char*)` primitive is declared and calls
///      `MahoSandboxM2GpuDriven::RunM2GpuDrivenVariantTests()` once.
///   2. It is PURE CPU: no device, no plugin install, no window, no file. The resolver is a `noexcept`
///      pure function over value types, so "this axis really matters" and "this variant emits exactly
///      these bytes" are CI facts in a process that never created a `VkDevice`.
///   3. The oracle is INDEPENDENT: `BuildDrawFragmentShaderSourceLegacy` / `...VertexShaderSourceLegacy` /
///      `BuildDecalFragmentSourceLegacy` are the pre-migration assemblers, kept VERBATIM in
///      `GPUDrivenShaders.h`. Every variant this suite grades is assembled BOTH ways and compared byte for
///      byte AND by SHA-256, so a single moved byte fails.
///   4. No compiler-warning suppression, no helper that swallows a failure, no `DIAGNOSTIC-ONLY` residue
///      header (the legacy bit constants below exist ONLY to drive the reconciliation and are named
///      `KLegacyBit*` so a grep for the deleted bare-bit prefix stays at zero).
///
/// ## The gates, and what each one actually proves
///
/// | gate | assertion |
/// |---|---|
/// | **G1** | the 14 legacy bits are a BIJECTION onto the axis values: every bit is claimed exactly once, the union is `0x3FFF`, and `LocalLightMode` / `BlendMode` fold their bits into ONE value |
/// | **G2** | the axis table is complete: 14 rows, `AxisIndex` == its position, `ValueCount` == the enum's `Count`, non-empty unique names |
/// | **G3** | every shader TYPE has a resolver branch (and an unknown type is REFUSED with a reason, never UB) |
/// | **G4** | all three usage tables cover all 14 axes exactly once; `NotApplicable` carries a reason, `Consumed` carries none |
/// | **G5** | every axis VALUE appears in at least one legal combination (no dead axis value) |
/// | **G5b** | every axis a type declares `Consumed` is SENSITIVE: there is a pair of legal combinations that differ in THAT axis only and in at least one output field |
/// | **G6** | the resolver is deterministic: two calls for one input produce identical bytes / fields |
/// | **G7** | the 16,384 bit patterns reconcile byte for byte (and the whole corpus shares one digest each way); the decal's 8 variants reconcile too |
/// | **G8** | the 12-behaviour-axis domain has at most 4096 legal combinations, and the measured count matches the pinned `KExpectedBehaviourLegalCount` |
/// | **packing** | `PackGpuDrivenDrawAxes` is a BIJECTION over the whole 14-axis domain (98,304 assignments, zero collisions) |
/// | **layout** | every legal combination's slots fit their group and every optional slot is inside the count it belongs to |
#pragma once

#include "../../../Plugins/Rendering/GPUDriven/Private/GPUDrivenShaders.h"

#include <Material/MaterialShaderABI.h>
#include <Render/ShaderProgramDesc.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace MahoSandboxM2GpuDriven
{

/// @brief The plugin's public variant namespace (the axes / resolver / tables).
namespace GV = Maho::GPUDriven;

/// @brief The plugin's private shader namespace (the assemblers under test and their oracles).
namespace GD = Maho::GPUDriven::Detail;

using Maho::EAxisUsageType;
using Maho::EVariantLegalityType;
using Maho::FMaterialHash128;
using Maho::FMaterialHasher;
using Maho::IsAxisUsageTableValid;

/// @brief The number of axes the draw family has (spelled once; the table asserts it too).
inline constexpr std::uint32_t KAxisCount = GV::KGpuDrivenDrawAxisCount;

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The DIAGNOSTIC-ONLY legacy bit word (G1's input and the reconciliation's driver)
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// These are the 14 bits the production code no longer has. They exist HERE ONLY, to map the pre-migration
// private bit word onto the public axes so the 16,384 legacy patterns can be fed to BOTH builders. They
// are named `KLegacyBit*` on purpose: the acceptance criterion is "the deleted bare-bit prefix appears
// repository is zero", and a test-local copy of the names would defeat it.

inline constexpr std::uint32_t KLegacyBitLinearOutput     = 1u << 0;  ///< 1
inline constexpr std::uint32_t KLegacyBitCsmShadow        = 1u << 1;  ///< 2
inline constexpr std::uint32_t KLegacyBitStandardDepth    = 1u << 2;  ///< 4
inline constexpr std::uint32_t KLegacyBitDepthBias        = 1u << 3;  ///< 8
inline constexpr std::uint32_t KLegacyBitEnvironment      = 1u << 4;  ///< 16
inline constexpr std::uint32_t KLegacyBitClusteredLights  = 1u << 5;  ///< 32
inline constexpr std::uint32_t KLegacyBitFroxelGrid       = 1u << 6;  ///< 64
inline constexpr std::uint32_t KLegacyBitSurfaceCacheGi   = 1u << 7;  ///< 128
inline constexpr std::uint32_t KLegacyBitVirtualShadowMap = 1u << 8;  ///< 256
inline constexpr std::uint32_t KLegacyBitAlphaBlend       = 1u << 9;  ///< 512
inline constexpr std::uint32_t KLegacyBitAdditiveBlend    = 1u << 10; ///< 1024
inline constexpr std::uint32_t KLegacyBitPremultiplied    = 1u << 11; ///< 2048
inline constexpr std::uint32_t KLegacyBitIndirectLighting = 1u << 12; ///< 4096
inline constexpr std::uint32_t KLegacyBitVoxelSdfAo       = 1u << 13; ///< 8192

/// @brief The union of every legacy bit: G1 requires the axis table's claims to add up to EXACTLY this.
inline constexpr std::uint32_t KLegacyBitMaskAll = 0x3FFFu;

/// @brief How many legacy bit patterns the 14-bit word has (the plan's "16,384 bit types").
inline constexpr std::uint32_t KLegacyPatternCount = 1u << 14;

/// @brief The measured legal count of the 12-behaviour-axis domain (G8), pinned after the P4 enumeration.
///
/// 2,368 colour combinations + 32 depth-only ones. The behaviour domain fixes the two INTERFACE axes to
/// `VertexStreams == PositionNormalUv0` / `BindlessMaterials == Off` so the number is device-independent.
inline constexpr std::uint32_t KExpectedBehaviourLegalCount = 2400u;

/// @brief G8's hard ceiling for the behaviour domain (the plan's `4096`).
inline constexpr std::uint32_t KBehaviourDomainCeiling = 4096u;

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// Small helpers
// ════════════════════════════════════════════════════════════════════════════════════════════════════

namespace Detail
{

/// @brief `Expect` with a per-fact label, so a failure names WHICH fact of one gate broke.
inline void ExpectFact(bool bCondition, std::string_view Prefix, std::string_view Fact)
{
	if (!bCondition)
	{
		std::printf("[M2] FAILED %.*s: %.*s\n", static_cast<int>(Prefix.size()), Prefix.data(),
			static_cast<int>(Fact.size()), Fact.data());
	}
	Expect(bCondition, std::string(Prefix).append(": ").append(Fact).c_str());
}

/// @brief SHA-256 (FIPS 180-4) of `Text`, through the engine's own content hasher.
[[nodiscard]] inline FMaterialHash128 DigestOf(std::string_view Text)
{
	FMaterialHasher Hasher;
	Hasher.AppendBytes(Text.data(), Text.size());
	return Hasher.Finalize128();
}

/// @brief A 64-bit digest of one resolution's OUTPUT (what G5b compares).
///
/// It covers the four fields the gate names -- `Legality`, the define list, the layout and the compiled
/// state -- and deliberately NOT `PackedAxes` / `Axes` (which differ by construction in exactly the pair
/// the gate is looking for; including them would make every pair "sensitive" and prove nothing).
[[nodiscard]] inline std::uint64_t DigestResolutionOutput(const GV::FGpuDrivenDrawResolution& Resolution)
{
	FMaterialHasher Hasher;
	const std::uint32_t Legality = static_cast<std::uint32_t>(Resolution.Legality);
	Hasher.AppendU32(Legality);
	Hasher.AppendU32(static_cast<std::uint32_t>(Resolution.Defines.Count));
	for (const GV::FGpuDrivenDrawDefineEntry& Entry : Resolution.Defines.GetEntries())
	{
		Hasher.AppendBytes(Entry.GetName().data(), Entry.GetName().size());
		Hasher.AppendU32(0x3D20u); // "= " marker, so `AB` + `C` cannot collide with `A` + `BC`
		Hasher.AppendBytes(Entry.GetValue().data(), Entry.GetValue().size());
		Hasher.AppendU32(0x0A0Au);
	}
	const GV::FGpuDrivenDrawLayout& Layout = Resolution.Layout;
	const std::uint32_t            LayoutWords[] = { Layout.UniformBindingCount,
		Layout.SampledTextureBindingCount, Layout.StorageBufferBindingCount,
		Layout.ShadowAtlasUniformSlot, Layout.EnvironmentUniformSlot, Layout.GiUniformSlot,
		Layout.GiTextureRelativeSlot, Layout.GiTextureAbsoluteBinding, Layout.VsmUniformSlot,
		Layout.VsmPoolRelativeSlot, Layout.IndirectFirstRelativeSlot,
		Layout.VoxelSdfFirstRelativeSlot, Layout.VoxelSdfCascadeCount,
		Layout.bBindlessSet1 ? 1u : 0u };
	for (const std::uint32_t Word : LayoutWords)
	{
		Hasher.AppendU32(Word);
	}
	const std::uint32_t StateWords[] = {
		static_cast<std::uint32_t>(Resolution.PipelineState.BlendMode),
		static_cast<std::uint32_t>(Resolution.PipelineState.DepthCompareOp),
		Resolution.PipelineState.bDepthWrite ? 1u : 0u,
		Resolution.PipelineState.bDepthBias ? 1u : 0u };
	for (const std::uint32_t Word : StateWords)
	{
		Hasher.AppendU32(Word);
	}
	return Hasher.Finalize64();
}

/// @brief The one-axis-different key of a combination (G5b's grouping): `PackedAxes` with `Axis` zeroed.
[[nodiscard]] inline std::uint32_t GroupKeyWithoutAxis(std::uint32_t PackedAxes, std::uint32_t Axis)
{
	return PackedAxes & ~(GV::GetGpuDrivenDrawAxisMask(Axis) << GV::KGpuDrivenDrawAxisPacking.Shift[Axis]);
}

/// @brief The `VertexStreams` axis value of a `(tangent, colour)` pair.
[[nodiscard]] inline constexpr GV::EGpuDrivenDrawStreamsType StreamsOf(bool bTangent, bool bColor) noexcept
{
	if (bTangent && bColor)
	{
		return GV::EGpuDrivenDrawStreamsType::TangentColor;
	}
	if (bTangent)
	{
		return GV::EGpuDrivenDrawStreamsType::Tangent;
	}
	return bColor ? GV::EGpuDrivenDrawStreamsType::Color
				  : GV::EGpuDrivenDrawStreamsType::PositionNormalUv0;
}

/// @brief The historical Set 0 slot arithmetic, restated here so the legacy VARIANT record can be filled.
///
/// It is the pre-M2-A rule (`GPUDrivenInternal.h`'s six helpers) written out again: the reconciliation
/// then compares a legacy source built from THESE numbers against a resolved variant whose numbers come
/// from `ComputeGpuDrivenDrawLayout`. If the two ever disagree the bytes differ, which is the whole point.
struct FLegacySlots
{
	std::uint32_t Environment = 0u;
	std::uint32_t Gi          = 0u;
	std::uint32_t Vsm         = 0u;
	std::uint32_t VsmPool     = 0u;
	std::uint32_t Indirect    = 0u;
	std::uint32_t VoxelSdf    = 0u;
	std::uint32_t Cascades    = 0u;
};

/// @brief `FLegacySlots` from the five legacy channel booleans (`bCsm`, `bEnv`, `bGi`, `bVsm`, `bIndirect`).
[[nodiscard]] inline constexpr FLegacySlots SolveLegacySlots(bool bCsm, bool bEnv, bool bGi, bool bVsm,
	bool bIndirect) noexcept
{
	FLegacySlots Slots{};
	Slots.Environment = bCsm ? 1u : 0u;
	Slots.Gi          = (bCsm ? 1u : 0u) + (bEnv ? 1u : 0u);
	Slots.Vsm         = Slots.Gi + (bGi ? 1u : 0u);
	const std::uint32_t VsmPoolRelative = (bCsm ? 1u : 0u) + (bGi ? 2u : 0u);
	Slots.VsmPool     = Maho::KMaxUniformBindings + VsmPoolRelative;
	const std::uint32_t IndirectRelative =
		bVsm ? (VsmPoolRelative + 1u) : ((bCsm ? 1u : 0u) + 2u);
	Slots.Indirect    = Maho::KMaxUniformBindings + IndirectRelative;
	const std::uint32_t VoxelRelative = IndirectRelative + (bIndirect ? 2u : 0u);
	Slots.VoxelSdf    = Maho::KMaxUniformBindings + VoxelRelative;
	const std::uint32_t Capacity = (VoxelRelative < Maho::KMaxSampledTextureBindings)
		? (Maho::KMaxSampledTextureBindings - VoxelRelative)
		: 0u;
	Slots.Cascades = (GV::KGpuDrivenDrawVoxelSdfMaxCascades < Capacity)
		? GV::KGpuDrivenDrawVoxelSdfMaxCascades
		: Capacity;
	return Slots;
}

/// @brief The 14 axes one legacy bit word denotes, or `false` when the word is not representable.
///
/// Two patterns have NO axis equivalent, and the pre-migration code could not compile them either:
///   * more than one blend bit at once (the blend axis has exactly ONE value per pipeline);
///   * the froxel grid without the flat light table (the grid indexes the table).
[[nodiscard]] inline bool TryMapLegacyBits(std::uint32_t Bits, GV::FGpuDrivenDrawAxes& OutAxes) noexcept
{
	const std::uint32_t BlendBits = Bits
		& (KLegacyBitAlphaBlend | KLegacyBitAdditiveBlend | KLegacyBitPremultiplied);
	std::uint32_t BlendCount = 0u;
	for (std::uint32_t Bit = 0u; Bit < 3u; ++Bit)
	{
		if ((BlendBits & (1u << (Bit + 9u))) != 0u)
		{
			++BlendCount;
		}
	}
	if (BlendCount > 1u)
	{
		return false;
	}
	if ((Bits & KLegacyBitFroxelGrid) != 0u && (Bits & KLegacyBitClusteredLights) == 0u)
	{
		return false;
	}

	GV::FGpuDrivenDrawAxes Axes{};
	Axes.Pass = GV::EGpuDrivenDrawPassType::Color;
	Axes.Output = ((Bits & KLegacyBitLinearOutput) != 0u) ? GV::EGpuDrivenDrawOutputType::LinearHdr
														 : GV::EGpuDrivenDrawOutputType::Ldr;
	Axes.Environment = ((Bits & KLegacyBitEnvironment) != 0u)
		? GV::EGpuDrivenDrawEnvironmentType::Physical
		: GV::EGpuDrivenDrawEnvironmentType::Off;
	Axes.ShadowAtlas = ((Bits & KLegacyBitCsmShadow) != 0u)
		? GV::EGpuDrivenDrawShadowAtlasType::CascadeAtlas
		: GV::EGpuDrivenDrawShadowAtlasType::Off;
	Axes.SunShadow = ((Bits & KLegacyBitVirtualShadowMap) != 0u)
		? GV::EGpuDrivenDrawSunShadowType::VirtualShadowMap
		: GV::EGpuDrivenDrawSunShadowType::Off;
	Axes.LocalLightMode = ((Bits & KLegacyBitFroxelGrid) != 0u)
		? GV::EGpuDrivenDrawLocalLightType::FroxelGrid
		: (((Bits & KLegacyBitClusteredLights) != 0u) ? GV::EGpuDrivenDrawLocalLightType::FlatTable
													 : GV::EGpuDrivenDrawLocalLightType::None);
	Axes.IndirectDiffuse = ((Bits & KLegacyBitSurfaceCacheGi) != 0u)
		? GV::EGpuDrivenDrawGiType::SurfaceCache
		: GV::EGpuDrivenDrawGiType::Off;
	Axes.IndirectSpecular = ((Bits & KLegacyBitIndirectLighting) != 0u)
		? GV::EGpuDrivenDrawSpecularType::ScreenProbe
		: GV::EGpuDrivenDrawSpecularType::Off;
	Axes.AmbientOcclusion = ((Bits & KLegacyBitVoxelSdfAo) != 0u) ? GV::EGpuDrivenDrawAoType::VoxelSdf
																 : GV::EGpuDrivenDrawAoType::Off;
	Axes.BlendMode = ((Bits & KLegacyBitAdditiveBlend) != 0u)
		? GV::EGpuDrivenDrawBlendType::Additive
		: (((Bits & KLegacyBitPremultiplied) != 0u) ? GV::EGpuDrivenDrawBlendType::Premultiplied
			: (((Bits & KLegacyBitAlphaBlend) != 0u) ? GV::EGpuDrivenDrawBlendType::Alpha
													 : GV::EGpuDrivenDrawBlendType::Opaque));
	Axes.DepthConvention = ((Bits & KLegacyBitStandardDepth) != 0u)
		? GV::EGpuDrivenDrawDepthType::Standard
		: GV::EGpuDrivenDrawDepthType::ReverseZ;
	Axes.DepthBias = ((Bits & KLegacyBitDepthBias) != 0u) ? GV::EGpuDrivenDrawBiasType::On
														  : GV::EGpuDrivenDrawBiasType::Off;
	OutAxes = Axes;
	return true;
}

/// @brief The legacy `FDrawShaderVariant` record of one bit word (the ORACLE's input).
[[nodiscard]] inline GD::FDrawShaderVariant MakeLegacyVariant(std::uint32_t Bits, bool bBindless,
	bool bTangent, bool bColor) noexcept
{
	const bool bCsm      = (Bits & KLegacyBitCsmShadow) != 0u;
	const bool bEnv      = (Bits & KLegacyBitEnvironment) != 0u;
	const bool bGi       = (Bits & KLegacyBitSurfaceCacheGi) != 0u;
	const bool bVsm      = (Bits & KLegacyBitVirtualShadowMap) != 0u;
	const bool bIndirect = (Bits & KLegacyBitIndirectLighting) != 0u;
	const FLegacySlots Slots = SolveLegacySlots(bCsm, bEnv, bGi, bVsm, bIndirect);

	GD::FDrawShaderVariant Variant{};
	Variant.bBindless             = bBindless;
	Variant.bTangent              = bTangent;
	Variant.bColor                = bColor;
	Variant.bLinearOutput         = (Bits & KLegacyBitLinearOutput) != 0u;
	Variant.bEnvironment          = bEnv;
	Variant.bClusteredLights      = (Bits & KLegacyBitClusteredLights) != 0u;
	Variant.bFroxelLightGrid      = (Bits & KLegacyBitFroxelGrid) != 0u;
	Variant.bCsmShadow            = bCsm;
	Variant.bSurfaceCacheGi       = bGi;
	Variant.bVirtualShadowMap     = bVsm;
	Variant.bIndirectLighting     = bIndirect;
	Variant.bVoxelSdfAo           = (Bits & KLegacyBitVoxelSdfAo) != 0u;
	Variant.EnvironmentSlot       = Slots.Environment;
	Variant.GiSlot                = Slots.Gi;
	Variant.VsmSlot               = Slots.Vsm;
	Variant.VsmPoolSlot           = Slots.VsmPool;
	Variant.IndirectSlot          = Slots.Indirect;
	Variant.VoxelSdfSlot          = Slots.VoxelSdf;
	Variant.VoxelSdfCascadeCount  = Slots.Cascades;
	return Variant;
}

/// @brief `(shader type, axes)` resolved for the platform the suite grades (`Vulkan12`, the bindless tier).
[[nodiscard]] inline GV::FGpuDrivenDrawResolution Resolve(GV::EGpuDrivenDrawShaderType Type,
	const GV::FGpuDrivenDrawAxes& Axes)
{
	return GV::ResolveGpuDrivenDrawVariant(Type, Axes, Maho::EShaderPlatformType::Vulkan12);
}

/// @brief One field-by-field proof that two resolutions are identical (G6's determinism gate).
[[nodiscard]] inline bool ResolutionsAreIdentical(const GV::FGpuDrivenDrawResolution& Lhs,
	const GV::FGpuDrivenDrawResolution& Rhs)
{
	if (Lhs.Legality != Rhs.Legality || Lhs.PackedAxes != Rhs.PackedAxes
		|| Lhs.Defines.Count != Rhs.Defines.Count || Lhs.Reason != Rhs.Reason)
	{
		return false;
	}
	for (std::uint32_t Index = 0u; Index < Lhs.Defines.Count; ++Index)
	{
		if (Lhs.Defines.Entries[Index].GetName() != Rhs.Defines.Entries[Index].GetName()
			|| Lhs.Defines.Entries[Index].GetValue() != Rhs.Defines.Entries[Index].GetValue())
		{
			return false;
		}
	}
	if (Lhs.Layout.UniformBindingCount != Rhs.Layout.UniformBindingCount
		|| Lhs.Layout.SampledTextureBindingCount != Rhs.Layout.SampledTextureBindingCount
		|| Lhs.Layout.StorageBufferBindingCount != Rhs.Layout.StorageBufferBindingCount
		|| Lhs.Layout.ShadowAtlasUniformSlot != Rhs.Layout.ShadowAtlasUniformSlot
		|| Lhs.Layout.EnvironmentUniformSlot != Rhs.Layout.EnvironmentUniformSlot
		|| Lhs.Layout.GiUniformSlot != Rhs.Layout.GiUniformSlot
		|| Lhs.Layout.GiTextureRelativeSlot != Rhs.Layout.GiTextureRelativeSlot
		|| Lhs.Layout.GiTextureAbsoluteBinding != Rhs.Layout.GiTextureAbsoluteBinding
		|| Lhs.Layout.VsmUniformSlot != Rhs.Layout.VsmUniformSlot
		|| Lhs.Layout.VsmPoolRelativeSlot != Rhs.Layout.VsmPoolRelativeSlot
		|| Lhs.Layout.IndirectFirstRelativeSlot != Rhs.Layout.IndirectFirstRelativeSlot
		|| Lhs.Layout.VoxelSdfFirstRelativeSlot != Rhs.Layout.VoxelSdfFirstRelativeSlot
		|| Lhs.Layout.VoxelSdfCascadeCount != Rhs.Layout.VoxelSdfCascadeCount
		|| Lhs.Layout.bBindlessSet1 != Rhs.Layout.bBindlessSet1)
	{
		return false;
	}
	return Lhs.PipelineState.BlendMode == Rhs.PipelineState.BlendMode
		&& Lhs.PipelineState.DepthCompareOp == Rhs.PipelineState.DepthCompareOp
		&& Lhs.PipelineState.bDepthWrite == Rhs.PipelineState.bDepthWrite
		&& Lhs.PipelineState.bDepthBias == Rhs.PipelineState.bDepthBias;
}

} // namespace Detail

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// G1 / G2 -- the axis table and the legacy-bit bijection
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief G1: the 14 legacy bits are partitioned by the AXES (not one bit per axis -- two are folded).
inline void TestG1LegacyBitBijection()
{
	// One row per AXIS: the bits its VALUES collectively explain. `LocalLightMode` claims TWO bits and
	// `BlendMode` claims THREE, which is exactly the point of the folding (plan §2.3 / D4: the old word was
	// not an orthogonal basis). The rows are indexed by the axis, so the row's own `Axis` field is a
	// restatement that must match its position.
	struct FClaim
	{
		GV::EGpuDrivenDrawAxisType Axis;
		std::uint32_t              Bits;
	};
	const FClaim Claims[KAxisCount] = {
		{ GV::EGpuDrivenDrawAxisType::PassType, 0u },
		{ GV::EGpuDrivenDrawAxisType::OutputSpace, KLegacyBitLinearOutput },
		{ GV::EGpuDrivenDrawAxisType::Environment, KLegacyBitEnvironment },
		{ GV::EGpuDrivenDrawAxisType::ShadowAtlas, KLegacyBitCsmShadow },
		{ GV::EGpuDrivenDrawAxisType::SunShadow, KLegacyBitVirtualShadowMap },
		{ GV::EGpuDrivenDrawAxisType::LocalLightMode,
			KLegacyBitClusteredLights | KLegacyBitFroxelGrid },
		{ GV::EGpuDrivenDrawAxisType::IndirectDiffuse, KLegacyBitSurfaceCacheGi },
		{ GV::EGpuDrivenDrawAxisType::IndirectSpecular, KLegacyBitIndirectLighting },
		{ GV::EGpuDrivenDrawAxisType::AmbientOcclusion, KLegacyBitVoxelSdfAo },
		{ GV::EGpuDrivenDrawAxisType::BlendMode,
			KLegacyBitAlphaBlend | KLegacyBitAdditiveBlend | KLegacyBitPremultiplied },
		{ GV::EGpuDrivenDrawAxisType::DepthConvention, KLegacyBitStandardDepth },
		{ GV::EGpuDrivenDrawAxisType::DepthBias, KLegacyBitDepthBias },
		{ GV::EGpuDrivenDrawAxisType::VertexStreams, 0u },
		{ GV::EGpuDrivenDrawAxisType::BindlessMaterials, 0u },
	};

	std::uint32_t Union     = 0u;
	std::uint32_t Seen      = 0u;
	bool          bDisjoint = true;
	bool          bOrdered  = true;
	for (std::uint32_t Axis = 0u; Axis < KAxisCount; ++Axis)
	{
		bOrdered  = bOrdered && static_cast<std::uint32_t>(Claims[Axis].Axis) == Axis;
		bDisjoint = bDisjoint && ((Seen & Claims[Axis].Bits) == 0u);
		Seen |= Claims[Axis].Bits;
		Union |= Claims[Axis].Bits;
	}

	Detail::ExpectFact(bOrdered, "M2.G1",
		"the claim table is indexed by the axis (its own `Axis` field matches its position)");
	Detail::ExpectFact(Union == KLegacyBitMaskAll, "M2.G1",
		"the axes claim EXACTLY the 14 legacy bits (union == 0x3FFF): no orphan bit, no extra bit");
	Detail::ExpectFact(bDisjoint, "M2.G1",
		"the per-axis claims are DISJOINT: no bit is explained by two axes");

	// Ten SINGLE-bit axes + two folded ones: the folded pair is what makes `14 bits != 14 axes`.
	std::uint32_t FoldedAxes = 0u;
	for (const FClaim& Claim : Claims)
	{
		std::uint32_t BitCount = 0u;
		for (std::uint32_t Bit = 0u; Bit < 14u; ++Bit)
		{
			if ((Claim.Bits & (1u << Bit)) != 0u)
			{
				++BitCount;
			}
		}
		if (BitCount > 1u)
		{
			++FoldedAxes;
		}
	}
	Detail::ExpectFact(FoldedAxes == 2u, "M2.G1",
		"exactly TWO axes fold several legacy bits (`LocalLightMode` = 2, `BlendMode` = 3)");

	// The single-bit mapping must be representable, and the ONE unmappable bit is the froxel grid without
	// its table (the grid indexes the table, so the pattern has no axis equivalent).
	bool          bMappingMatches = true;
	std::uint32_t Unmappable      = 0u;
	for (std::uint32_t Bit = 0u; Bit < 14u; ++Bit)
	{
		const std::uint32_t    LegacyBit = 1u << Bit;
		GV::FGpuDrivenDrawAxes Axes{};
		if (!Detail::TryMapLegacyBits(LegacyBit, Axes))
		{
			++Unmappable;
			bMappingMatches = bMappingMatches && (LegacyBit == KLegacyBitFroxelGrid);
			continue;
		}
		bMappingMatches = bMappingMatches && Axes.IsInRange();
	}
	Detail::ExpectFact(bMappingMatches && Unmappable == 1u, "M2.G1",
		"every single legacy bit maps to a representable axis record; only grid-without-table is unmappable");

	// The two representations of the light bits must fold onto the SAME axis, in the same order.
	GV::FGpuDrivenDrawAxes Table{};
	GV::FGpuDrivenDrawAxes Grid{};
	const bool bTableMapped = Detail::TryMapLegacyBits(KLegacyBitClusteredLights, Table);
	const bool bGridMapped =
		Detail::TryMapLegacyBits(KLegacyBitClusteredLights | KLegacyBitFroxelGrid, Grid);
	Detail::ExpectFact(bTableMapped && bGridMapped
			&& Table.LocalLightMode == GV::EGpuDrivenDrawLocalLightType::FlatTable
			&& Grid.LocalLightMode == GV::EGpuDrivenDrawLocalLightType::FroxelGrid,
		"M2.G1", "the two light bits fold onto the ONE `LocalLightMode` axis (table / table+grid)");

	// The three blend bits fold onto the ONE `BlendMode` axis, one value each.
	bool bBlendFold = true;
	for (std::uint32_t Bit = 0u; Bit < 3u; ++Bit)
	{
		GV::FGpuDrivenDrawAxes Blend{};
		bBlendFold = bBlendFold
			&& Detail::TryMapLegacyBits(1u << (Bit + 9u), Blend)
			&& static_cast<std::uint32_t>(Blend.BlendMode) == Bit + 1u;
	}
	Detail::ExpectFact(bBlendFold, "M2.G1",
		"the three blend bits fold onto the ONE `BlendMode` axis (Alpha / Additive / Premultiplied)");
}

/// @brief G2: the table is complete, ordered and its `ValueCount`s are the enums' own `Count`s.
inline void TestG2AxisTable()
{
	Detail::ExpectFact(GV::KGpuDrivenDrawAxes.size() == KAxisCount, "M2.G2",
		"the axis table has exactly 14 rows");
	Detail::ExpectFact(Maho::IsAxisTableValid(
			std::span<const Maho::FAxisDesc>(GV::KGpuDrivenDrawAxes.data(), GV::KGpuDrivenDrawAxes.size())),
		"M2.G2", "`IsAxisTableValid` accepts the table (indices in order, names unique and non-empty)");

	const std::uint32_t ValueCounts[KAxisCount] = {
		static_cast<std::uint32_t>(GV::EGpuDrivenDrawPassType::Count),
		static_cast<std::uint32_t>(GV::EGpuDrivenDrawOutputType::Count),
		static_cast<std::uint32_t>(GV::EGpuDrivenDrawEnvironmentType::Count),
		static_cast<std::uint32_t>(GV::EGpuDrivenDrawShadowAtlasType::Count),
		static_cast<std::uint32_t>(GV::EGpuDrivenDrawSunShadowType::Count),
		static_cast<std::uint32_t>(GV::EGpuDrivenDrawLocalLightType::Count),
		static_cast<std::uint32_t>(GV::EGpuDrivenDrawGiType::Count),
		static_cast<std::uint32_t>(GV::EGpuDrivenDrawSpecularType::Count),
		static_cast<std::uint32_t>(GV::EGpuDrivenDrawAoType::Count),
		static_cast<std::uint32_t>(GV::EGpuDrivenDrawBlendType::Count),
		static_cast<std::uint32_t>(GV::EGpuDrivenDrawDepthType::Count),
		static_cast<std::uint32_t>(GV::EGpuDrivenDrawBiasType::Count),
		static_cast<std::uint32_t>(GV::EGpuDrivenDrawStreamsType::Count),
		static_cast<std::uint32_t>(GV::EGpuDrivenDrawBindlessType::Count),
	};
	bool bCountsMatch = true;
	bool bNamesMatch  = true;
	for (std::uint32_t Axis = 0u; Axis < KAxisCount; ++Axis)
	{
		bCountsMatch = bCountsMatch && GV::KGpuDrivenDrawAxes[Axis].ValueCount == ValueCounts[Axis];
		bNamesMatch  = bNamesMatch && !GV::KGpuDrivenDrawAxes[Axis].Name.empty();
	}
	Detail::ExpectFact(bCountsMatch, "M2.G2",
		"every `ValueCount` equals its value enum's `Count` (a mismatch would silently shift the key)");
	Detail::ExpectFact(bNamesMatch, "M2.G2", "every axis carries a non-empty diagnostic name");
	Detail::ExpectFact(GV::KGpuDrivenDrawAxes[static_cast<std::size_t>(
			GV::EGpuDrivenDrawAxisType::BlendMode)].ValueCount == 4u
			&& GV::KGpuDrivenDrawAxes[static_cast<std::size_t>(
				GV::EGpuDrivenDrawAxisType::LocalLightMode)].ValueCount == 3u,
		"M2.G2", "the two FOLDED axes have 4 and 3 values (blend / local lights)");
	Detail::ExpectFact(GV::KGpuDrivenDrawAxes[static_cast<std::size_t>(
			GV::EGpuDrivenDrawAxisType::VertexStreams)].bInterface
			&& GV::KGpuDrivenDrawAxes[static_cast<std::size_t>(
				GV::EGpuDrivenDrawAxisType::BindlessMaterials)].bInterface
			&& GV::KGpuDrivenDrawAxes[static_cast<std::size_t>(
				GV::EGpuDrivenDrawAxisType::PassType)].bInterface,
		"M2.G2", "the three INTERFACE axes are flagged (they change the pipeline layout, not just the text)");
	Detail::ExpectFact(Maho::GetVariantDomainSize(std::span<const Maho::FAxisDesc>(
			GV::KGpuDrivenDrawAxes.data(), GV::KGpuDrivenDrawAxes.size())) == 98304ull,
		"M2.G2", "the full 14-axis domain is 98,304 assignments (2^10 * 3 * 4 * 4 * 2)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// G3 -- one resolver branch per shader type, and an unknown type is refused (never UB)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief G3: every `EGpuDrivenDrawShaderType` resolves, and a bogus type is refused WITH A REASON.
inline void TestG3ResolverBranches()
{
	// The colour stages read a colour axis record; the depth stage reads a depth-only one.
	GV::FGpuDrivenDrawAxes ColorAxes{};
	ColorAxes.Environment = GV::EGpuDrivenDrawEnvironmentType::Physical;
	ColorAxes.Output      = GV::EGpuDrivenDrawOutputType::LinearHdr;

	GV::FGpuDrivenDrawAxes DepthAxes{};
	DepthAxes.Pass = GV::EGpuDrivenDrawPassType::DepthOnly;

	const GV::FGpuDrivenDrawResolution Vertex = Detail::Resolve(GV::EGpuDrivenDrawShaderType::DrawVertex,
		ColorAxes);
	const GV::FGpuDrivenDrawResolution Fragment = Detail::Resolve(GV::EGpuDrivenDrawShaderType::DrawFragment,
		ColorAxes);
	const GV::FGpuDrivenDrawResolution Depth = Detail::Resolve(GV::EGpuDrivenDrawShaderType::DepthOnlyVertex,
		DepthAxes);

	Detail::ExpectFact(Vertex.Legality == EVariantLegalityType::Legal, "M2.G3",
		"`DrawVertex` resolves a colour axis record");
	Detail::ExpectFact(Fragment.Legality == EVariantLegalityType::Legal, "M2.G3",
		"`DrawFragment` resolves a colour axis record");
	Detail::ExpectFact(Depth.Legality == EVariantLegalityType::Legal, "M2.G3",
		"`DepthOnlyVertex` resolves a depth-only axis record");

	// The three types agree about EVERYTHING except their define list: the axes, the layout, the state and
	// the key are the same record, which is what lets one resolution serve one pipeline's two stages.
	Detail::ExpectFact(Vertex.PackedAxes == Fragment.PackedAxes, "M2.G3",
		"the vertex and fragment stages of one colour variant share `PackedAxes`");
	Detail::ExpectFact(Vertex.Layout.UniformBindingCount == Fragment.Layout.UniformBindingCount
			&& Vertex.Layout.SampledTextureBindingCount == Fragment.Layout.SampledTextureBindingCount
			&& Vertex.Layout.StorageBufferBindingCount == Fragment.Layout.StorageBufferBindingCount,
		"M2.G3", "the two colour stages share one descriptor-set layout");
	Detail::ExpectFact(Depth.Defines.Count == 0u, "M2.G3",
		"the depth-only stage emits NO define (its every axis is layout / state, not text)");
	Detail::ExpectFact(Vertex.Defines.Count == 0u, "M2.G3",
		"the draw vertex stage emits no define for this variant (neither optional stream is present)");

	// A bogus type must be REFUSED with a reason, not silently resolved.
	const GV::FGpuDrivenDrawResolution Bogus =
		Detail::Resolve(static_cast<GV::EGpuDrivenDrawShaderType>(7u), ColorAxes);
	Detail::ExpectFact(Bogus.Legality == EVariantLegalityType::IllegalByDesign && !Bogus.Reason.empty(),
		"M2.G3", "an unknown shader type is IllegalByDesign with a non-empty reason");

	// The type / `PassType` contradiction is refused as well (a caller bug must not compile).
	const GV::FGpuDrivenDrawResolution WrongType =
		Detail::Resolve(GV::EGpuDrivenDrawShaderType::DrawFragment, DepthAxes);
	Detail::ExpectFact(WrongType.Legality == EVariantLegalityType::IllegalByDesign
			&& !WrongType.Reason.empty(),
		"M2.G3", "`DrawFragment` on a DepthOnly axis record is refused with a reason");

	// The five dependency rules, each with its own reason (C2: a refusal explains itself).
	struct FRule
	{
		std::string_view       Label;
		GV::FGpuDrivenDrawAxes Axes;
	};
	std::array<FRule, 6> Rules{};
	Rules[0].Label               = "LocalLightMode without Environment";
	Rules[0].Axes.LocalLightMode = GV::EGpuDrivenDrawLocalLightType::FlatTable;
	Rules[1].Label               = "IndirectDiffuse without Environment";
	Rules[1].Axes.IndirectDiffuse = GV::EGpuDrivenDrawGiType::SurfaceCache;
	Rules[2].Label                = "IndirectSpecular without IndirectDiffuse";
	Rules[2].Axes.Environment     = GV::EGpuDrivenDrawEnvironmentType::Physical;
	Rules[2].Axes.IndirectSpecular = GV::EGpuDrivenDrawSpecularType::ScreenProbe;
	Rules[3].Label                = "AmbientOcclusion without Environment";
	Rules[3].Axes.AmbientOcclusion = GV::EGpuDrivenDrawAoType::VoxelSdf;
	Rules[4].Label          = "SunShadow without Environment";
	Rules[4].Axes.SunShadow = GV::EGpuDrivenDrawSunShadowType::VirtualShadowMap;
	Rules[5].Label           = "ShadowAtlas on a depth-only pass";
	Rules[5].Axes.Pass        = GV::EGpuDrivenDrawPassType::DepthOnly;
	Rules[5].Axes.ShadowAtlas = GV::EGpuDrivenDrawShadowAtlasType::CascadeAtlas;

	for (const FRule& Rule : Rules)
	{
		const GV::FGpuDrivenDrawResolution Refused =
			Detail::Resolve(GV::EGpuDrivenDrawShaderType::DrawFragment, Rule.Axes);
		const bool bRefused = Refused.Legality != EVariantLegalityType::Legal && !Refused.Reason.empty();
		Detail::ExpectFact(bRefused, "M2.G3", Rule.Label);
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// G4 -- the usage tables: every axis, every type, and the reason discipline
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief G4: all three tables cover all 14 axes exactly once, with the `Consumed` / reason discipline.
inline void TestG4UsageTables()
{
	const std::array<const Maho::FAxisUsageEntry*, 3> Tables = { GV::KDrawVertexAxes.data(),
		GV::KDrawFragmentAxes.data(), GV::KDepthOnlyVertexAxes.data() };
	const std::array<std::size_t, 3> Sizes = { GV::KDrawVertexAxes.size(), GV::KDrawFragmentAxes.size(),
		GV::KDepthOnlyVertexAxes.size() };
	const std::array<const char*, 3> Names = { "DrawVertex", "DrawFragment", "DepthOnlyVertex" };

	for (std::size_t Index = 0u; Index < Tables.size(); ++Index)
	{
		const bool bValid = IsAxisUsageTableValid(
			std::span<const Maho::FAxisUsageEntry>(Tables[Index], Sizes[Index]), KAxisCount);
		Detail::ExpectFact(bValid, "M2.G4", Names[Index]);
		Detail::ExpectFact(Sizes[Index] == KAxisCount, "M2.G4",
			std::string(Names[Index]).append(": the table has one row per axis"));
	}

	// The `NotApplicable` axes must be exactly the ones that CANNOT vary for that type; `Consumed` must be
	// the rest. This is what makes "declared but never read" impossible: G5b proves the consumed half.
	std::uint32_t ConsumedCounts[3] = { 0u, 0u, 0u };
	for (std::uint32_t TypeIndex = 0u; TypeIndex < 3u; ++TypeIndex)
	{
		for (std::uint32_t Axis = 0u; Axis < KAxisCount; ++Axis)
		{
			if (GV::IsGpuDrivenDrawAxisConsumed(static_cast<GV::EGpuDrivenDrawShaderType>(TypeIndex), Axis))
			{
				++ConsumedCounts[TypeIndex];
			}
		}
	}
	Detail::ExpectFact(ConsumedCounts[0] == 12u, "M2.G4",
		"`DrawVertex` consumes 12 of 14 axes (`PassType` selects the type, `OutputSpace` is a fragment "
		"define)");
	Detail::ExpectFact(ConsumedCounts[1] == 13u, "M2.G4", "`DrawFragment` consumes 13 of 14 axes");
	Detail::ExpectFact(ConsumedCounts[2] == 4u, "M2.G4",
		"`DepthOnlyVertex` consumes exactly the four axes its layout / state still reads");
	Detail::ExpectFact(!GV::IsGpuDrivenDrawAxisConsumed(GV::EGpuDrivenDrawShaderType::DrawFragment,
			static_cast<std::uint32_t>(GV::EGpuDrivenDrawAxisType::PassType)),
		"M2.G4", "`PassType` is `NotApplicable` for a type (with a reason) rather than falsely consumed");
	Detail::ExpectFact(!GV::IsGpuDrivenDrawAxisConsumed(GV::EGpuDrivenDrawShaderType::DepthOnlyVertex,
			static_cast<std::uint32_t>(GV::EGpuDrivenDrawAxisType::BindlessMaterials)),
		"M2.G4", "`DepthOnlyVertex` declares `BindlessMaterials` not applicable");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The packing bijection (the PSO key's only variant field)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `Unpack(Pack(x)) == x` over the WHOLE domain, plus "no two assignments share a word".
inline void TestPackingBijection()
{
	const std::uint64_t Total = Maho::GetVariantDomainSize(
		std::span<const Maho::FAxisDesc>(GV::KGpuDrivenDrawAxes.data(), GV::KGpuDrivenDrawAxes.size()));
	std::unordered_set<std::uint32_t> Words;
	Words.reserve(static_cast<std::size_t>(Total));
	bool bRoundTrip = true;
	bool bUnique    = true;
	for (std::uint64_t Index = 0ull; Index < Total; ++Index)
	{
		std::array<std::uint32_t, KAxisCount> Values{};
		std::uint64_t                         Remaining = Index;
		for (std::uint32_t Axis = KAxisCount; Axis-- > 0u;)
		{
			const std::uint64_t Radix = GV::KGpuDrivenDrawAxes[Axis].ValueCount;
			Values[Axis] = static_cast<std::uint32_t>(Remaining % Radix);
			Remaining /= Radix;
		}
		const GV::FGpuDrivenDrawAxes Axes =
			GV::MakeGpuDrivenDrawAxes(std::span<const std::uint32_t>(Values.data(), Values.size()));
		const std::uint32_t Packed = GV::PackGpuDrivenDrawAxes(Axes);
		bRoundTrip = bRoundTrip && (GV::UnpackGpuDrivenDrawAxes(Packed) == Axes);
		const std::size_t Before = Words.size();
		(void)Words.insert(Packed);
		bUnique = bUnique && (Words.size() == Before + 1u);
	}
	Detail::ExpectFact(bRoundTrip, "M2.pack", "`Unpack(Pack(axes)) == axes` for every assignment");
	Detail::ExpectFact(bUnique, "M2.pack",
		"the packing is INJECTIVE over the whole domain (no two variants share a PSO key)");
	Detail::ExpectFact(Words.size() == static_cast<std::size_t>(Total), "M2.pack",
		"one distinct word per assignment (the bit segments are wide enough)");
	Detail::ExpectFact(GV::KGpuDrivenDrawAxisPacking.TotalBits <= 32u, "M2.pack",
		"the packed word fits the `std::uint32_t` the PSO key stores");
	Detail::ExpectFact(GV::KGpuDrivenDrawAxisPacking.TotalBits == 17u, "M2.pack",
		"the packing is padding-free: 17 bits, not a padded 18 / 24 / 32");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// G5 / G5b / G8 / layout safety -- ONE enumeration per type, four facts
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The domain walk that grades coverage (G5), single-axis sensitivity (G5b), the count (G8) and
///        the descriptor-set safety of every legal combination.
inline void TestDomainGates()
{
	const Maho::EShaderPlatformType Platform = Maho::EShaderPlatformType::Vulkan12;

	// G5 is graded over the UNION of the three types: a value no type can legally take is a dead value.
	std::array<std::array<bool, 4>, KAxisCount> ValueSeen{};
	std::uint32_t                              BehaviourLegal = 0u;
	bool                                       bLayoutSafe    = true;
	bool                                       bSensitiveAll  = true;

	for (std::uint32_t TypeIndex = 0u; TypeIndex < 3u; ++TypeIndex)
	{
		const GV::EGpuDrivenDrawShaderType Type = static_cast<GV::EGpuDrivenDrawShaderType>(TypeIndex);
		std::array<std::unordered_map<std::uint32_t, std::uint64_t>, KAxisCount> Groups;
		std::array<bool, KAxisCount> Sensitive{};
		std::uint32_t                Legal = 0u;

		const std::uint64_t Examined = GV::EnumerateGpuDrivenDrawVariants(Type, Platform,
			[&](const GV::FGpuDrivenDrawAxes& Axes, const GV::FGpuDrivenDrawResolution& Resolution)
			{
				if (Resolution.Legality != EVariantLegalityType::Legal)
				{
					return;
				}
				++Legal;
				// G8 counts the BEHAVIOUR domain: the two interface axes pinned to their legacy-neutral
				// values, so the number is device- and geometry-independent.
				if (Axes.VertexStreams == GV::EGpuDrivenDrawStreamsType::PositionNormalUv0
					&& Axes.BindlessMaterials == GV::EGpuDrivenDrawBindlessType::Off
					&& Type != GV::EGpuDrivenDrawShaderType::DrawVertex)
				{
					++BehaviourLegal;
				}
				for (std::uint32_t Axis = 0u; Axis < KAxisCount; ++Axis)
				{
					const std::uint32_t Value = GV::GetGpuDrivenDrawAxisValue(Axes, Axis);
					ValueSeen[Axis][Value] = true;
				}
				// G5b: group by "every axis except this one" and require the group to disagree with itself
				// somewhere. A `Consumed` axis with ONE output across its whole legal domain is exactly the
				// "declared but never read" defect.
				const std::uint64_t Output = Detail::DigestResolutionOutput(Resolution);
				for (std::uint32_t Axis = 0u; Axis < KAxisCount; ++Axis)
				{
					if (Sensitive[Axis] || !GV::IsGpuDrivenDrawAxisConsumed(Type, Axis))
					{
						continue;
					}
					const std::uint32_t Key   = Detail::GroupKeyWithoutAxis(Resolution.PackedAxes, Axis);
					const auto          Found = Groups[Axis].find(Key);
					if (Found == Groups[Axis].end())
					{
						Groups[Axis].emplace(Key, Output);
					}
					else if (Found->second != Output)
					{
						Sensitive[Axis] = true;
					}
				}
				// Descriptor-set safety: a declared count must fit its group, and an armed channel's slot
				// must be INSIDE the count it was declared with (a gap is an unbound descriptor).
				const GV::FGpuDrivenDrawLayout& Layout = Resolution.Layout;
				bLayoutSafe = bLayoutSafe
					&& Layout.UniformBindingCount <= Maho::KMaxUniformBindings
					&& Layout.SampledTextureBindingCount <= Maho::KMaxSampledTextureBindings
					&& Layout.StorageBufferBindingCount <= Maho::KMaxStorageBufferBindings;
				if (Axes.ShadowAtlas != GV::EGpuDrivenDrawShadowAtlasType::Off)
				{
					bLayoutSafe = bLayoutSafe && Layout.ShadowAtlasUniformSlot < Layout.UniformBindingCount
						&& 0u < Layout.SampledTextureBindingCount;
				}
				if (Axes.Environment == GV::EGpuDrivenDrawEnvironmentType::Physical)
				{
					bLayoutSafe = bLayoutSafe && Layout.EnvironmentUniformSlot < Layout.UniformBindingCount;
				}
				if (Axes.LocalLightMode != GV::EGpuDrivenDrawLocalLightType::None)
				{
					bLayoutSafe = bLayoutSafe && 3u < Layout.StorageBufferBindingCount;
				}
				if (Axes.LocalLightMode == GV::EGpuDrivenDrawLocalLightType::FroxelGrid)
				{
					bLayoutSafe = bLayoutSafe && 4u < Layout.StorageBufferBindingCount;
				}
				if (Axes.IndirectDiffuse != GV::EGpuDrivenDrawGiType::Off)
				{
					bLayoutSafe = bLayoutSafe && Layout.GiUniformSlot < Layout.UniformBindingCount
						&& Layout.GiTextureRelativeSlot + 1u < Layout.SampledTextureBindingCount
						&& 6u < Layout.StorageBufferBindingCount;
				}
				if (Axes.SunShadow != GV::EGpuDrivenDrawSunShadowType::Off)
				{
					bLayoutSafe = bLayoutSafe && Layout.VsmUniformSlot < Layout.UniformBindingCount
						&& Layout.VsmPoolRelativeSlot < Layout.SampledTextureBindingCount
						&& 7u < Layout.StorageBufferBindingCount;
				}
				if (Axes.IndirectSpecular != GV::EGpuDrivenDrawSpecularType::Off)
				{
					bLayoutSafe = bLayoutSafe
						&& Layout.IndirectFirstRelativeSlot + 1u < Layout.SampledTextureBindingCount;
				}
				if (Axes.AmbientOcclusion != GV::EGpuDrivenDrawAoType::Off)
				{
					bLayoutSafe = bLayoutSafe && Layout.VoxelSdfCascadeCount > 0u
						&& Layout.VoxelSdfFirstRelativeSlot + Layout.VoxelSdfCascadeCount
							<= Layout.SampledTextureBindingCount;
				}
				if (Type == GV::EGpuDrivenDrawShaderType::DepthOnlyVertex)
				{
					bLayoutSafe = bLayoutSafe && !Layout.bBindlessSet1;
				}
			});
		Detail::ExpectFact(Examined == 98304ull, "M2.G5", "the enumerator walks the whole 98,304 domain");
		Detail::ExpectFact(Legal > 0u, "M2.G5", "each shader type has at least one legal combination");

		// G5b: the axes this type declares `Consumed` must all be sensitive within its legal domain.
		for (std::uint32_t Axis = 0u; Axis < KAxisCount; ++Axis)
		{
			if (!GV::IsGpuDrivenDrawAxisConsumed(Type, Axis))
			{
				continue;
			}
			if (!Sensitive[Axis])
			{
				bSensitiveAll = false;
				std::printf("[M2] G5b: %s ignores axis '%s'\n", GV::ToString(Type),
					std::string(GV::KGpuDrivenDrawAxes[Axis].Name).c_str());
			}
		}
		std::printf("[M2] %s: legal=%u of 98304\n", GV::ToString(Type), Legal);
	}

	Detail::ExpectFact(bSensitiveAll, "M2.G5b",
		"EVERY axis a type declares `Consumed` is sensitive: a legal pair differs in that axis only and in "
		"at least one of Defines / Layout / PipelineState");
	Detail::ExpectFact(bLayoutSafe, "M2.layout",
		"every legal combination's slots fit their Set 0 group and stay inside the declared counts");

	// G5: no dead axis value.
	bool bCovered = true;
	for (std::uint32_t Axis = 0u; Axis < KAxisCount; ++Axis)
	{
		for (std::uint32_t Value = 0u; Value < GV::KGpuDrivenDrawAxes[Axis].ValueCount; ++Value)
		{
			if (!ValueSeen[Axis][Value])
			{
				bCovered = false;
				std::printf("[M2] G5: axis '%s' value %u never occurs in a legal combination\n",
					std::string(GV::KGpuDrivenDrawAxes[Axis].Name).c_str(), Value);
			}
		}
	}
	Detail::ExpectFact(bCovered, "M2.G5",
		"every axis VALUE occurs in at least one legal combination (no dead value)");

	// G8: the ceiling, and the measured count.
	Detail::ExpectFact(BehaviourLegal <= KBehaviourDomainCeiling, "M2.G8",
		"the 12-behaviour-axis domain stays under the 4096 ceiling");
	Detail::ExpectFact(BehaviourLegal == KExpectedBehaviourLegalCount, "M2.G8",
		"the measured behaviour-domain legal count equals the pinned 2400");
	std::printf("[M2] behaviour-domain legal combinations: %u (ceiling %u)\n", BehaviourLegal,
		KBehaviourDomainCeiling);
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// G6 -- determinism
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief G6: two resolutions of one input are identical, field by field, and so are two assemblies.
inline void TestG6Determinism()
{
	struct FCase
	{
		std::string_view       Label;
		GV::FGpuDrivenDrawAxes Axes;
	};
	std::array<FCase, 4> Cases{};
	Cases[0].Label          = "G6.plain";
	Cases[1].Label          = "G6.full stack";
	Cases[1].Axes.Output    = GV::EGpuDrivenDrawOutputType::LinearHdr;
	Cases[1].Axes.Environment       = GV::EGpuDrivenDrawEnvironmentType::Physical;
	Cases[1].Axes.LocalLightMode    = GV::EGpuDrivenDrawLocalLightType::FroxelGrid;
	Cases[1].Axes.ShadowAtlas       = GV::EGpuDrivenDrawShadowAtlasType::CascadeAtlas;
	Cases[1].Axes.IndirectDiffuse   = GV::EGpuDrivenDrawGiType::SurfaceCache;
	Cases[1].Axes.SunShadow         = GV::EGpuDrivenDrawSunShadowType::VirtualShadowMap;
	Cases[1].Axes.IndirectSpecular  = GV::EGpuDrivenDrawSpecularType::ScreenProbe;
	Cases[1].Axes.AmbientOcclusion  = GV::EGpuDrivenDrawAoType::VoxelSdf;
	Cases[1].Axes.VertexStreams     = GV::EGpuDrivenDrawStreamsType::TangentColor;
	Cases[1].Axes.BindlessMaterials = GV::EGpuDrivenDrawBindlessType::On;
	Cases[2].Label                  = "G6.depth-only";
	Cases[2].Axes.Pass              = GV::EGpuDrivenDrawPassType::DepthOnly;
	Cases[2].Axes.DepthConvention   = GV::EGpuDrivenDrawDepthType::Standard;
	Cases[2].Axes.DepthBias         = GV::EGpuDrivenDrawBiasType::On;
	Cases[3].Label                  = "G6.alpha blend";
	Cases[3].Axes.Environment       = GV::EGpuDrivenDrawEnvironmentType::Physical;
	Cases[3].Axes.BlendMode         = GV::EGpuDrivenDrawBlendType::Alpha;

	for (const FCase& Case : Cases)
	{
		const GV::EGpuDrivenDrawShaderType Type =
			(Case.Axes.Pass == GV::EGpuDrivenDrawPassType::DepthOnly)
			? GV::EGpuDrivenDrawShaderType::DepthOnlyVertex
			: GV::EGpuDrivenDrawShaderType::DrawFragment;
		const GV::FGpuDrivenDrawResolution First  = Detail::Resolve(Type, Case.Axes);
		const GV::FGpuDrivenDrawResolution Second = Detail::Resolve(Type, Case.Axes);
		Detail::ExpectFact(Detail::ResolutionsAreIdentical(First, Second), "M2.G6", Case.Label);
		Detail::ExpectFact(First.Legality == EVariantLegalityType::Legal, "M2.G6", Case.Label);
	}

	// The assembly is deterministic too (one append loop over a fixed part list).
	const GV::FGpuDrivenDrawResolution Full = Detail::Resolve(GV::EGpuDrivenDrawShaderType::DrawFragment,
		Cases[1].Axes);
	const std::string FirstAssembly  = GD::BuildDrawFragmentShaderSource(Full);
	const std::string SecondAssembly = GD::BuildDrawFragmentShaderSource(Full);
	Detail::ExpectFact(FirstAssembly == SecondAssembly && !FirstAssembly.empty(), "M2.G6",
		"two assemblies of one resolution are byte-identical");
	Detail::ExpectFact(Detail::DigestOf(FirstAssembly) == Detail::DigestOf(SecondAssembly), "M2.G6",
		"two assemblies of one resolution share a SHA-256 digest");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// G7 -- the 16,384 legacy bit patterns, byte for byte (and the decal's 8 variants)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief G7 (draw): every representable legacy bit pattern's FRAGMENT source, new versus oracle.
///
/// The two interface axes are pinned (`VertexStreams == PositionNormalUv0`, `BindlessMaterials == On`) so
/// the corpus is the plan's "16,384 bit patterns with the bindless header", i.e. the harder of the two
/// header forms. The vertex stage is reconciled separately (four stream masks x two bindless forms).
inline void TestG7DrawReconciliation()
{
	FMaterialHasher NewCorpus;
	FMaterialHasher LegacyCorpus;
	std::uint32_t   Mapped        = 0u;
	std::uint32_t   Unmappable    = 0u;
	std::uint32_t   Illegal       = 0u;
	std::uint32_t   Assembled     = 0u;
	std::uint32_t   FirstMismatch = 0xFFFFFFFFu;

	for (std::uint32_t Bits = 0u; Bits < KLegacyPatternCount; ++Bits)
	{
		GV::FGpuDrivenDrawAxes Axes{};
		if (!Detail::TryMapLegacyBits(Bits, Axes))
		{
			++Unmappable;
			continue;
		}
		++Mapped;
		Axes.BindlessMaterials = GV::EGpuDrivenDrawBindlessType::On;
		const GV::FGpuDrivenDrawResolution Resolution =
			Detail::Resolve(GV::EGpuDrivenDrawShaderType::DrawFragment, Axes);
		if (Resolution.Legality != EVariantLegalityType::Legal)
		{
			++Illegal;
			continue;
		}
		const GD::FDrawShaderVariant LegacyVariant = Detail::MakeLegacyVariant(Bits, true, false, false);
		const std::string            Legacy        = GD::BuildDrawFragmentShaderSourceLegacy(LegacyVariant);
		const std::string            Fresh         = GD::BuildDrawFragmentShaderSource(Resolution);
		if (Legacy != Fresh)
		{
			if (FirstMismatch == 0xFFFFFFFFu)
			{
				FirstMismatch = Bits;
				std::printf("[M2] G7: first mismatch at bits=0x%04X (%zu B new / %zu B legacy)\n", Bits,
					Fresh.size(), Legacy.size());
			}
		}
		else
		{
			NewCorpus.AppendBytes(Fresh.data(), Fresh.size());
			LegacyCorpus.AppendBytes(Legacy.data(), Legacy.size());
		}
		++Assembled;
	}

	const FMaterialHash128 NewDigest    = NewCorpus.Finalize128();
	const FMaterialHash128 LegacyDigest = LegacyCorpus.Finalize128();
	std::printf("[M2] G7 draw corpus: mapped=%u unmappable=%u illegal=%u assembled=%u\n", Mapped,
		Unmappable, Illegal, Assembled);
	std::printf("[M2] G7 draw new=%s legacy=%s\n", NewDigest.ToHexString().c_str(),
		LegacyDigest.ToHexString().c_str());

	Detail::ExpectFact(Mapped + Unmappable == KLegacyPatternCount, "M2.G7",
		"every one of the 16,384 bit patterns is either mapped or explicitly unmappable");
	Detail::ExpectFact(Unmappable > 0u && Mapped > 0u, "M2.G7",
		"the corpus exercises BOTH sides of the mapping (the multi-blend / grid-without-table patterns "
		"have no axis equivalent)");
	Detail::ExpectFact(FirstMismatch == 0xFFFFFFFFu, "M2.G7",
		"HARD: every legal bit pattern's fragment source is BYTE-IDENTICAL to the pre-migration builder");
	Detail::ExpectFact(Assembled > 1000u, "M2.G7",
		"the reconciliation covers more than a thousand legal permutations (not a sample)");
	Detail::ExpectFact(NewDigest == LegacyDigest && NewDigest.IsValid(), "M2.G7",
		"HARD: the two corpora share one SHA-256 digest (the baseline F7 pins)");

	// The VERTEX stage: four stream masks x two bindless forms (the vertex stage ignores bindless, so the
	// second pair also proves that the axis genuinely does not reach it).
	bool bVertexEqual = true;
	for (std::uint32_t Mask = 0u; Mask < 4u; ++Mask)
	{
		const bool bTangent = (Mask & 1u) != 0u;
		const bool bColor   = (Mask & 2u) != 0u;
		for (std::uint32_t Bindless = 0u; Bindless < 2u; ++Bindless)
		{
			GV::FGpuDrivenDrawAxes Axes{};
			Axes.VertexStreams     = Detail::StreamsOf(bTangent, bColor);
			Axes.BindlessMaterials = (Bindless != 0u) ? GV::EGpuDrivenDrawBindlessType::On
													  : GV::EGpuDrivenDrawBindlessType::Off;
			const GV::FGpuDrivenDrawResolution Resolution =
				Detail::Resolve(GV::EGpuDrivenDrawShaderType::DrawVertex, Axes);
			const std::string Fresh = GD::BuildDrawVertexShaderSource(Resolution);
			const std::string Legacy = GD::BuildDrawVertexShaderSourceLegacy(
				Detail::MakeLegacyVariant(0u, Bindless != 0u, bTangent, bColor));
			bVertexEqual = bVertexEqual && (Fresh == Legacy) && !Fresh.empty();
		}
	}
	Detail::ExpectFact(bVertexEqual, "M2.G7",
		"HARD: the draw VERTEX stage is byte-identical for all four stream masks (both bindless forms)");

	// The DEPTH-ONLY stage: it emits no define, so the resolution's list must be empty and the assembled
	// bytes must equal the retained position-only desc.
	GV::FGpuDrivenDrawAxes DepthAxes{};
	DepthAxes.Pass      = GV::EGpuDrivenDrawPassType::DepthOnly;
	DepthAxes.DepthBias = GV::EGpuDrivenDrawBiasType::On;
	const GV::FGpuDrivenDrawResolution DepthResolution =
		Detail::Resolve(GV::EGpuDrivenDrawShaderType::DepthOnlyVertex, DepthAxes);
	Detail::ExpectFact(DepthResolution.Legality == EVariantLegalityType::Legal
			&& DepthResolution.Defines.Count == 0u,
		"M2.G7", "the depth-only resolution is legal and emits no define");
	Detail::ExpectFact(GD::BuildDepthOnlyVertexShaderSource(DepthResolution)
			== GD::BuildPositionOnlyVertexShaderSourceLegacy(),
		"M2.G7", "HARD: the depth-only stage is byte-identical to the retained oracle");
}

/// @brief G7 (decal): all EIGHT `(csm, lights, modulate)` variants, new versus oracle.
inline void TestG7DecalReconciliation()
{
	bool             bAllEqual = true;
	std::uint32_t    Assembled = 0u;
	FMaterialHasher  NewCorpus;
	FMaterialHasher  LegacyCorpus;
	for (std::uint32_t Flags = 0u; Flags < 8u; ++Flags)
	{
		const bool bCsm      = (Flags & 1u) != 0u;
		const bool bLights   = (Flags & 2u) != 0u;
		const bool bModulate = (Flags & 4u) != 0u;
		const std::string Legacy = GD::BuildDecalFragmentSourceLegacy(bCsm, bLights, bModulate);
		const std::string Fresh  = GD::BuildDecalFragmentSource(bCsm, bLights, bModulate);
		bAllEqual                = bAllEqual && (Legacy == Fresh) && !Fresh.empty();
		NewCorpus.AppendBytes(Fresh.data(), Fresh.size());
		LegacyCorpus.AppendBytes(Legacy.data(), Legacy.size());
		++Assembled;
	}
	Detail::ExpectFact(Assembled == 8u && bAllEqual, "M2.G7",
		"HARD: all eight decal variants are BYTE-IDENTICAL to the pre-migration builder");
	Detail::ExpectFact(NewCorpus.Finalize128() == LegacyCorpus.Finalize128(), "M2.G7",
		"HARD: the decal corpus shares one SHA-256 digest");
}

/// @brief The decal DOMAIN gates: 3 axes, 8 combinations, all legal, every axis sensitive.
inline void TestDecalDomain()
{
	Detail::ExpectFact(GV::KGpuDrivenDecalAxes.size() == GV::KGpuDrivenDecalAxisCount
			&& GV::KGpuDrivenDecalAxisCount == 3u,
		"M2.decal", "the decal family has three axes");
	Detail::ExpectFact(IsAxisUsageTableValid(
			std::span<const Maho::FAxisUsageEntry>(GV::KDecalFragmentAxes.data(),
				GV::KDecalFragmentAxes.size()),
			GV::KGpuDrivenDecalAxisCount),
		"M2.decal", "the decal fragment usage table covers all three axes");
	Detail::ExpectFact(Maho::GetVariantDomainSize(std::span<const Maho::FAxisDesc>(
			GV::KGpuDrivenDecalAxes.data(), GV::KGpuDrivenDecalAxes.size())) == 8ull,
		"M2.decal", "the decal domain is exactly 8 combinations");

	// Every axis is SENSITIVE and every combination is legal (the module compiles all eight).
	bool                        bAllLegal = true;
	std::array<std::uint64_t, 8> Digests{};
	const Maho::EShaderPlatformType Platform = Maho::EShaderPlatformType::Vulkan12;
	for (std::uint32_t Flags = 0u; Flags < 8u; ++Flags)
	{
		GV::FGpuDrivenDecalAxes Axes{};
		Axes.bCsmShadow   = (Flags & 1u) != 0u;
		Axes.bLocalLights = (Flags & 2u) != 0u;
		Axes.bModulate    = (Flags & 4u) != 0u;
		const GV::FGpuDrivenDecalResolution Resolution =
			GV::ResolveGpuDrivenDecalVariant(Axes, Platform);
		bAllLegal = bAllLegal && Resolution.Legality == EVariantLegalityType::Legal;

		FMaterialHasher Hasher;
		Hasher.AppendU32(static_cast<std::uint32_t>(Resolution.Defines.Count));
		for (const GV::FGpuDrivenDrawDefineEntry& Entry : Resolution.Defines.GetEntries())
		{
			Hasher.AppendBytes(Entry.GetName().data(), Entry.GetName().size());
			Hasher.AppendBytes(Entry.GetValue().data(), Entry.GetValue().size());
		}
		Hasher.AppendU32(Resolution.Layout.UniformBindingCount);
		Hasher.AppendU32(Resolution.Layout.StorageBufferBindingCount);
		Hasher.AppendU32(Resolution.Layout.SampledTextureBindingCount);
		Hasher.AppendU32(static_cast<std::uint32_t>(Resolution.PipelineState.BlendMode));
		Digests[Flags] = Hasher.Finalize64();
	}
	// Single-axis sensitivity: bit 0 / 1 / 2 of the flag word ARE the three axes, so `Flags` and
	// `Flags ^ (1 << Axis)` are a pair that differs in exactly that axis.
	bool bSensitiveAll = true;
	for (std::uint32_t Axis = 0u; Axis < 3u; ++Axis)
	{
		bool bSensitive = false;
		for (std::uint32_t Flags = 0u; Flags < 8u; ++Flags)
		{
			if ((Flags & (1u << Axis)) == 0u)
			{
				bSensitive = bSensitive || (Digests[Flags] != Digests[Flags | (1u << Axis)]);
			}
		}
		bSensitiveAll = bSensitiveAll && bSensitive;
	}
	Detail::ExpectFact(bAllLegal, "M2.decal", "all eight decal combinations are legal");
	Detail::ExpectFact(bSensitiveAll, "M2.decal",
		"G5b: each of the three decal axes is sensitive (a pair differing in it alone changes the output)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// M2-H: the TWO HARD contracts the factory black frame exposed
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// Both are properties of THIS file's subject (the variant domain), and both were violated by a plausible
// looking pair of values, which is exactly why they are pinned here rather than trusted:
//
//   H1 -- THE DEPTH CONTRACT. `GPUDriven.DepthPrepass` writes, for bucket 0, the depth the colour pass
//         then interpolates from the SAME `pc.uViewProj * World` (both stages declare
//         `invariant gl_Position`). A Reverse-Z pass therefore has to compare `GreaterOrEqual` -- UE's
//         `CF_DepthNearOrEqual` -- because a strict `>` tests every prepassed opaque fragment against its
//         own depth and discards it. The shipped frame proved the cost: 11 069 opaque meshes gone, only
//         the sky / blended glass / `DepthTest=false` decals left (`mean=19.34, dark=50.9%`).
//   H2 -- THE DFAO SLOT CONTRACT. `ComputeGpuDrivenDrawLayout` derives the cascade count from the AO axis
//         (`bAo ? min(4, capacity) : 0`), so asking it with `AmbientOcclusion == Off` answers `0
//         cascades` no matter how many sampled slots are free. The module asked exactly that while it was
//         deciding whether to arm the channel, so it reported "the Set 0 sampled group is full (first free
//         slot 1 of 8)" on a group with seven free slots and never armed the DFAO / `MinSkyVisibility`.
//         The module now queries with the AO axis ARMED; these assertions are what make that mandatory.

/// @brief M2-H: both prepass contracts, over the whole legacy bit corpus.
inline void TestDepthPrepassAndDfaoSlotContracts()
{
	std::uint32_t ReverseZCount  = 0u;
	std::uint32_t StandardCount  = 0u;
	bool          bReverseZOk    = true;
	bool          bStandardOk    = true;
	std::uint32_t DfaoOffCases   = 0u;
	std::uint32_t DfaoArmedCases = 0u;
	bool          bDfaoOffZero   = true;
	bool          bDfaoArmedFit  = true;
	bool          bDfaoExpected  = true;

	for (std::uint32_t Bits = 0u; Bits < KLegacyPatternCount; ++Bits)
	{
		GV::FGpuDrivenDrawAxes Axes{};
		if (!Detail::TryMapLegacyBits(Bits, Axes))
		{
			continue;
		}
		Axes.BindlessMaterials = GV::EGpuDrivenDrawBindlessType::On;
		const GV::FGpuDrivenDrawResolution Resolution =
			Detail::Resolve(GV::EGpuDrivenDrawShaderType::DrawFragment, Axes);
		if (Resolution.Legality != EVariantLegalityType::Legal)
		{
			continue;
		}

		// H1: one depth image, one compare convention.
		if (Axes.DepthConvention == GV::EGpuDrivenDrawDepthType::Standard)
		{
			++StandardCount;
			bStandardOk = bStandardOk
				&& Resolution.PipelineState.DepthCompareOp == Maho::ERHICompareOp::LessOrEqual;
		}
		else
		{
			++ReverseZCount;
			// `Greater` is the defect, `Less` would invert the pass, so the assertion names the ONE value
			// that satisfies "the nearest fragment wins AND the prepass' own fragment is accepted".
			bReverseZOk = bReverseZOk
				&& Resolution.PipelineState.DepthCompareOp == Maho::ERHICompareOp::GreaterOrEqual;
		}

		// H2: the AO axis gates the cascade count, so the arming query has to arm it.
		if (Axes.Pass == GV::EGpuDrivenDrawPassType::Color
			&& Axes.Environment == GV::EGpuDrivenDrawEnvironmentType::Physical
			&& Axes.AmbientOcclusion == GV::EGpuDrivenDrawAoType::Off)
		{
			++DfaoOffCases;
			bDfaoOffZero = bDfaoOffZero && Resolution.Layout.VoxelSdfCascadeCount == 0u;

			GV::FGpuDrivenDrawAxes ProbeAxes = Axes;
			ProbeAxes.AmbientOcclusion       = GV::EGpuDrivenDrawAoType::VoxelSdf;
			const GV::FGpuDrivenDrawResolution Armed =
				Detail::Resolve(GV::EGpuDrivenDrawShaderType::DrawFragment, ProbeAxes);
			if (Armed.Legality != EVariantLegalityType::Legal)
			{
				continue;
			}
			++DfaoArmedCases;
			const std::uint32_t FirstSlot = Armed.Layout.VoxelSdfFirstRelativeSlot;
			const std::uint32_t Capacity = (FirstSlot < Maho::KMaxSampledTextureBindings)
				? (Maho::KMaxSampledTextureBindings - FirstSlot)
				: 0u;
			const std::uint32_t Expected = (GV::KGpuDrivenDrawVoxelSdfMaxCascades < Capacity)
				? GV::KGpuDrivenDrawVoxelSdfMaxCascades
				: Capacity;
			bDfaoExpected = bDfaoExpected && Armed.Layout.VoxelSdfCascadeCount == Expected;
			bDfaoArmedFit = bDfaoArmedFit
				&& FirstSlot + Armed.Layout.VoxelSdfCascadeCount <= Maho::KMaxSampledTextureBindings
				&& Armed.Layout.SampledTextureBindingCount
					>= FirstSlot + Armed.Layout.VoxelSdfCascadeCount;
			// A group with a free slot MUST arm at least one cascade: that is the exact contradiction the
			// module used to report ("group full, first free slot 1 of 8").
			if (FirstSlot < Maho::KMaxSampledTextureBindings)
			{
				bDfaoArmedFit = bDfaoArmedFit && Armed.Layout.VoxelSdfCascadeCount > 0u;
			}
		}
	}

	Detail::ExpectFact(ReverseZCount > 0u && StandardCount > 0u, "M2.H1",
		"the corpus exercises BOTH depth conventions (so the two assertions below are not the same test)");
	Detail::ExpectFact(bReverseZOk, "M2.H1",
		"HARD: every legal Reverse-Z resolution compares DepthCompareOp::GreaterOrEqual (UE's "
		"CF_DepthNearOrEqual) -- a strict `Greater` discards every fragment the depth prepass just wrote");
	Detail::ExpectFact(bStandardOk, "M2.H1",
		"every legal STANDARD-convention resolution keeps DepthCompareOp::LessOrEqual");

	Detail::ExpectFact(DfaoOffCases > 0u && DfaoArmedCases > 0u, "M2.H2",
		"the corpus exercises both sides of the DFAO slot query (AO off and AO armed)");
	Detail::ExpectFact(bDfaoOffZero, "M2.H2",
		"with AmbientOcclusion == Off the layout reports 0 cascades: the arming query MUST NOT use these "
		"axes (that is the defect: a full group reported for an empty one)");
	Detail::ExpectFact(bDfaoExpected, "M2.H2",
		"HARD: with AmbientOcclusion == VoxelSdf the cascade count is min(4, free sampled slots)");
	Detail::ExpectFact(bDfaoArmedFit, "M2.H2",
		"HARD: an armed DFAO channel always fits its Set 0 group AND binds at least one cascade whenever a "
		"slot is free (never 'group full' while `VoxelSdfFirstRelativeSlot < 8`)");

	// The FACTORY's own axis set, spelled out: this is the frame that reported `first free slot 1 of 8`.
	// GI pair (2) + VSM pool (1) + screen-probe pair (2) == 5 sampled slots before the clipmaps, so the
	// channel gets `min(4, 8 - 5) == 3` cascades at relative slot 5 -- the `cascades=3` the log must print.
	GV::FGpuDrivenDrawAxes FactoryAxes{};
	FactoryAxes.Pass             = GV::EGpuDrivenDrawPassType::Color;
	FactoryAxes.Environment      = GV::EGpuDrivenDrawEnvironmentType::Physical;
	FactoryAxes.SunShadow        = GV::EGpuDrivenDrawSunShadowType::VirtualShadowMap;
	FactoryAxes.LocalLightMode   = GV::EGpuDrivenDrawLocalLightType::FroxelGrid;
	FactoryAxes.IndirectDiffuse  = GV::EGpuDrivenDrawGiType::SurfaceCache;
	FactoryAxes.IndirectSpecular = GV::EGpuDrivenDrawSpecularType::ScreenProbe;
	FactoryAxes.AmbientOcclusion = GV::EGpuDrivenDrawAoType::VoxelSdf;
	FactoryAxes.BindlessMaterials = GV::EGpuDrivenDrawBindlessType::On;
	const GV::FGpuDrivenDrawResolution Factory = Detail::Resolve(
		GV::EGpuDrivenDrawShaderType::DrawFragment, FactoryAxes);
	std::printf("[M2] H2 factory axes: firstSlot=%u cascades=%u sampledBindings=%u (capacity %u)\n",
		Factory.Layout.VoxelSdfFirstRelativeSlot, Factory.Layout.VoxelSdfCascadeCount,
		Factory.Layout.SampledTextureBindingCount, Maho::KMaxSampledTextureBindings);
	Detail::ExpectFact(Factory.Legality == EVariantLegalityType::Legal
			&& Factory.Layout.VoxelSdfCascadeCount > 0u
			&& Factory.Layout.VoxelSdfFirstRelativeSlot == 5u
			&& Factory.Layout.VoxelSdfCascadeCount == 3u,
		"M2.H2", "HARD: the factory's armed DFAO channel lands at sampled slot 5 with 3 cascades (not 0)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// M2-I: THE SHADER DEBUG VIEW'S ORDINAL ABI (`EGPUDrivenDebugViewType`)
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// The view is ONE ordinal that travels to the fragment stage in the environment block's reserved lane
// (`GroundBounce.w`), so it is a GPU ABI exactly like a bit layout: renumbering a channel silently
// re-labels every capture that ever used it, and a parse that WRAPS hands a caller who asked for a
// diagnostic the PBR frame instead. Both properties are pinned here, on the PUBLIC surface
// (`GpuDrivenDebugViewTypeName` / `ParseGpuDrivenDebugViewType` / `KGPUDrivenDebugViewCount`) -- which is
// all a host, a console variable or an ini file ever touches, so a host regression in any of the three
// entry points (`--debug-view=`, `r.GPUDriven.DebugView`, `IGPUDrivenService::SetDebugView`) fails here.
inline void TestDebugViewDomain()
{
	struct FExpectedView
	{
		Maho::EGPUDrivenDebugViewType Type;
		std::uint32_t                 Ordinal;
		std::string_view              Name;
	};
	// The order is the ABI's, not the test's: `None == 0` is what keeps `GroundBounce.w == 0` the PBR frame.
	const std::array<FExpectedView, 9> Expected{{
		{ Maho::EGPUDrivenDebugViewType::None,                 0u, "none"     },
		{ Maho::EGPUDrivenDebugViewType::BaseColor,            1u, "albedo"   },
		{ Maho::EGPUDrivenDebugViewType::WorldNormal,          2u, "normal"   },
		{ Maho::EGPUDrivenDebugViewType::RoughnessMetalnessAo, 3u, "orm"      },
		{ Maho::EGPUDrivenDebugViewType::DirectLighting,       4u, "direct"   },
		{ Maho::EGPUDrivenDebugViewType::IndirectLighting,     5u, "indirect" },
		{ Maho::EGPUDrivenDebugViewType::SunShadow,            6u, "shadow"   },
		{ Maho::EGPUDrivenDebugViewType::Emissive,             7u, "emissive" },
		{ Maho::EGPUDrivenDebugViewType::LocalLightCount,      8u, "lights"   },
	}};

	Detail::ExpectFact(Expected.size() == static_cast<std::size_t>(Maho::KGPUDrivenDebugViewCount)
			&& Maho::KGPUDrivenDebugViewCount == 9u,
		"M2.I", "KGPUDrivenDebugViewCount is the ordinal bound and the table below covers EVERY view");

	bool bOrdinalsPinned = true;
	bool bNamesExact     = true;
	bool bNamesUnique    = true;
	bool bRoundTrip      = true;
	bool bCaseFolded     = true;
	bool bOrdinalSpelled = true;
	std::unordered_set<std::string_view> SeenNames;
	std::unordered_set<std::uint32_t>    SeenOrdinals;
	char                                 Spellings[2][16] = {};
	for (const FExpectedView& Row : Expected)
	{
		bOrdinalsPinned = bOrdinalsPinned
			&& static_cast<std::uint32_t>(Row.Type) == Row.Ordinal
			&& SeenOrdinals.insert(Row.Ordinal).second;

		const std::string_view Name = Maho::GpuDrivenDebugViewTypeName(Row.Type);
		bNamesExact  = bNamesExact && Name == Row.Name;
		bNamesUnique = bNamesUnique && SeenNames.insert(Name).second && !Name.empty();

		// The CLI / CVar spelling -> ordinal: both `--debug-view=` and `r.GPUDriven.DebugView` go through it.
		const std::optional<Maho::EGPUDrivenDebugViewType> Parsed =
			Maho::ParseGpuDrivenDebugViewType(Row.Name);
		bRoundTrip = bRoundTrip && Parsed.has_value() && *Parsed == Row.Type;

		// Case-insensitive: a shell (or a hand-typed console command) that upper-cases its argument must not
		// change which channel is measured.
		std::string Upper(Row.Name);
		for (char& Character : Upper)
		{
			Character = (Character >= 'a' && Character <= 'z')
				? static_cast<char>(Character - ('a' - 'A'))
				: Character;
		}
		const std::optional<Maho::EGPUDrivenDebugViewType> UpperParsed =
			Maho::ParseGpuDrivenDebugViewType(Upper);
		bCaseFolded = bCaseFolded && UpperParsed.has_value() && *UpperParsed == Row.Type;

		// The decimal and `0x` spellings an external tool / an ini file writes.
		std::snprintf(Spellings[0], sizeof(Spellings[0]), "%u", Row.Ordinal);
		std::snprintf(Spellings[1], sizeof(Spellings[1]), "0x%X", Row.Ordinal);
		const std::optional<Maho::EGPUDrivenDebugViewType> Decimal =
			Maho::ParseGpuDrivenDebugViewType(Spellings[0]);
		const std::optional<Maho::EGPUDrivenDebugViewType> Hex =
			Maho::ParseGpuDrivenDebugViewType(Spellings[1]);
		bOrdinalSpelled = bOrdinalSpelled && Decimal.has_value() && *Decimal == Row.Type
			&& Hex.has_value() && *Hex == Row.Type;
	}
	Detail::ExpectFact(bOrdinalsPinned, "M2.I",
		"HARD: the ordinals ARE the GPU ABI and are pinned value by value (None == 0 keeps "
		"GroundBounce.w == 0 the untouched PBR frame)");
	Detail::ExpectFact(bNamesExact, "M2.I",
		"every ordinal's name is the documented spelling (none/albedo/normal/orm/direct/indirect/shadow/"
		"emissive/lights) -- a renamed channel breaks the CLI silently");
	Detail::ExpectFact(bNamesUnique, "M2.I",
		"the names are non-empty and unique, so a name parses back to exactly ONE view");
	Detail::ExpectFact(bRoundTrip, "M2.I",
		"HARD: ParseGpuDrivenDebugViewType(GpuDrivenDebugViewTypeName(T)) == T for every T (the CLI, the "
		"CVar and the log all speak the same spelling)");
	Detail::ExpectFact(bCaseFolded, "M2.I",
		"the parse is case-insensitive (an upper-cased argument selects the SAME view)");
	Detail::ExpectFact(bOrdinalSpelled, "M2.I",
		"the decimal and 0x ordinal spellings parse to the same view (the CVar / ini / external-tool path)");

	// The enum's own long names are accepted too, so neither the short CLI spelling nor the enumerator is a
	// dead end (`"BaseColor"` upper-cased is `"BASECOLOR"`; the parser folds the case and matches `basecolor`).
	Detail::ExpectFact(
		Maho::ParseGpuDrivenDebugViewType("BaseColor") == Maho::EGPUDrivenDebugViewType::BaseColor
			&& Maho::ParseGpuDrivenDebugViewType("WorldNormal") == Maho::EGPUDrivenDebugViewType::WorldNormal
			&& Maho::ParseGpuDrivenDebugViewType("RoughnessMetalnessAo")
				== Maho::EGPUDrivenDebugViewType::RoughnessMetalnessAo,
		"M2.I", "the enumerators' own long names are accepted alongside the short CLI names");

	// REFUSALS. Every one of these must be `nullopt`: "asked for a diagnostic, silently got the PBR frame"
	// is precisely the failure the flag exists to prevent, so the parser never guesses and never wraps.
	const std::array<std::string_view, 10> Refused{{
		"",                      // no text at all
		" ",                     // whitespace is NOT trimmed: a padded ini value is a mistake, not a view
		"9",                     // one past the highest ordinal
		"10",                    //
		"0x9",                   //
		"-1",                    //
		"albedo2",               // a name with a suffix is not a name
		"none2",                 //
		"4294967296",            // 2^32: wraps to 0 == None without the overflow guard (silent wrap)
		"99999999999999999999",  // far past 2^64 as well
	}};
	bool bRefused = true;
	for (const std::string_view Text : Refused)
	{
		bRefused = bRefused && !Maho::ParseGpuDrivenDebugViewType(Text).has_value();
	}
	Detail::ExpectFact(bRefused, "M2.I",
		"HARD: an empty / padded / out-of-range / wrapped / suffixed spelling is REFUSED (nullopt), never "
		"mapped onto a different view");

	// The clamp bound `SetDebugView` uses is exactly "one past the last ordinal", so the last channel can
	// never be clamped away by an off-by-one.
	Detail::ExpectFact(
		static_cast<std::uint32_t>(Maho::EGPUDrivenDebugViewType::LocalLightCount) + 1u
			== Maho::KGPUDrivenDebugViewCount,
		"M2.I", "the last ordinal + 1 IS the count (no off-by-one can hide the last channel)");

	std::printf("[M2] I: shader debug view ABI ok (%u ordinals; the parse refuses every non-view)\n",
		Maho::KGPUDrivenDebugViewCount);
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The entry point
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs the whole M2-A suite (G1-G8 + G5b + packing + layout + the 16,384 reconciliation).
inline void RunM2GpuDrivenVariantTests()
{
	TestG1LegacyBitBijection();
	TestG2AxisTable();
	TestG3ResolverBranches();
	TestG4UsageTables();
	TestPackingBijection();
	TestDomainGates();
	TestG6Determinism();
	TestG7DrawReconciliation();
	TestDecalDomain();
	TestG7DecalReconciliation();
	TestDepthPrepassAndDfaoSlotContracts();
	TestDebugViewDomain();
	std::printf("[M2] GPUDriven draw variant domain: G1-G8 + G5b + 16,384-pattern reconciliation done\n");
}

} // namespace MahoSandboxM2GpuDriven