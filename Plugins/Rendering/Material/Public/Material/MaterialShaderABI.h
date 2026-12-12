/// @file
/// @brief The `VertexFactory x Material x Pass` orthogonal ABI: the content-hash aliases, the shader
///        permutation key, the "expected set" layout descriptor and the AUTHORITATIVE
///        `ShouldCompileMaterialPermutation` pruning function.
///
/// Everything here is header-only and pure CPU, for two reasons:
///   1. the pruning matrix is a SPECIFICATION, not an implementation detail — the Sandbox unit test grades
///      every cell of it without installing a plugin, and a future `GPUDriven` / `WorldFX` consumer gets the
///      identical answer from the header rather than from a service round trip;
///   2. the content hasher must be identical in the plugin, in the DDC file name and in a test, or a cache
///      "hit" would silently return another material's SPIR-V.
///
/// The hasher is the engine's ONE SHA-256 (FIPS 180-4), `Maho::FContentHasher` from
/// `<Shader/ContentHash.h>` — owned by the `ShaderProgram` plugin (F3-F7 / M0), which also uses it for
/// `FProgramKey`, the `MHSL` header/section checks and the ShaderDDC. `FMaterialHash128` /
/// `FMaterialHasher` are `using` aliases, so every historical call site and every on-disk DDC key is
/// byte-identical. SHA-256 is chosen over a rolling hash because the DDC key must be collision resistant
/// against ADVERSARIAL input (a generated material is machine-authored, so "unlikely to collide" is not a
/// guarantee anymore).
#pragma once

#include <Material/MaterialIR.h>
#include <Material/MaterialParamLayout.h>
#include <Material/MaterialTypes.h>
#include <Shader/ContentHash.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The content hash and the hasher -- OWNED BY `ShaderProgram`, aliased here
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// F3-F7 / M0: the FIPS 180-4 SHA-256 that used to be written out in this file moved to
// `Plugins/Rendering/ShaderProgram/Public/Shader/ContentHash.h`, which is now the ONE SHA-256 in the repository
// (`ShaderLibrary.bin`'s header / section checks, `FProgramKey`, the ShaderDDC and this material DDC all
// hash with it). Two copies would be a correctness hazard rather than a duplication: a cache "hit"
// between a writer that truncated at 128 bits and a reader that truncated at 64 would silently return
// another program's bytes.
//
// The historical names are ALIASES, so every existing call site, every method signature and every DDC
// key is byte-identical:
//   - `FMaterialHash128` == `FContentHash128` (`IsValid` / `==` / `!=` / `<` / `ToHexString`);
//   - `FMaterialHasher`  == `FContentHasher`  (`Reset` / `AppendBytes` / `AppendU32` / `AppendU64` /
//                                              `AppendFloat` / `AppendText` / `AppendBool` /
//                                              `Finalize128`, plus `Finalize64` / `Finalize256`).

using FMaterialHash128 = FContentHash128;
using FMaterialHasher  = FContentHasher;

static_assert(sizeof(FMaterialHash128) == 16, "a content hash is two 64-bit halves");
static_assert(std::is_trivially_copyable_v<FMaterialHash128>,
	"the material DDC key crosses a DLL boundary as a bare 16-byte value");
// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) Build/logic version stamps that participate in EVERY key
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Bumped whenever the GLSL emitter's output changes for the same input (glyph of the codegen).
///
/// R7A: `2` -- the unified `MaterialParamSSBO` declaration grew with the capacity ABI
/// (`Header[65536]` / `ParamData[131072]` / `TextureRefs[65536]` / `CustomData[16384]`, see
/// `Material/MaterialSsboCapacity.h`). A warm ShaderDDC entry produced by version `1` declares the OLD,
/// SMALLER arrays, so reusing it would make a shader read past its own block: the version is part of
/// `ComputeMaterialEnvironmentHash`, so bumping it is what invalidates exactly those entries.
inline constexpr std::uint32_t KMaterialCompilerVersion = 2u;

/// @brief Bumped whenever `MaterialShadersCommon.h`'s prelude changes.
inline constexpr std::uint32_t KMaterialTemplateVersion = 1u;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2b) The three key hashes -- RUNTIME (`Material`), never the compiler
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// M3 / F6.3 moved the GLSL emitter, the static analyzer and the CPU math oracle into the
// `MaterialCompiler` (`TYPE Compiler`) plugin, and `Material` (`TYPE Runtime`) must not depend on it.
// These three hashes, however, are still needed by the RUNTIME every frame:
//   - `FMaterialShaderKey::StaticParamHash` / `EnvironmentHash` / `RenderStateHash` are the permutation
//     identity a registered material's job table is keyed on -- computing them needs no device, no GLSL
//     and no analyzer;
//   - a COOKED (`.mcmat`) material is registered with ZERO compiler in the process, and it must still
//     produce the same permutation identity, or a hot reload of one and the same material would land in
//     two different job slots.
//
// They used to live in `MaterialStaticAnalyzer.h/.cpp` (now a Compiler-only translation unit). They are
// PURE functions of the IR, so they moved HERE -- the header that already owns the key they feed -- with
// their bodies UNCHANGED, which is what keeps every already-published key byte-identical.

/// @brief The STATIC SWITCH values of a Master Material, hashed (`FMaterialShaderKey::StaticParamHash`).
///
/// Collects the `StaticSwitch` parameters, SORTS them by name and hashes `(name, type, defaultBool)`.
/// Only a static switch can force a recompile, so this is the only value set in the key.
[[nodiscard]] inline FMaterialHash128 ComputeMaterialStaticParamHash(const FMaterialAsset& Master)
{
	std::vector<const FMaterialParamDesc*> Statics;
	for (const FMaterialParamDesc& Param : Master.Params)
	{
		if (Param.SpaceType == EMaterialParamSpaceType::StaticSwitch && !Param.bDeprecated)
		{
			Statics.push_back(&Param);
		}
	}
	std::sort(Statics.begin(), Statics.end(),
		[](const FMaterialParamDesc* Lhs, const FMaterialParamDesc* Rhs) noexcept
		{
			return Lhs->Name < Rhs->Name;
		});

	FMaterialHasher Hasher;
	Hasher.AppendText("MahoMaterialStaticParams");
	Hasher.AppendU32(static_cast<std::uint32_t>(Statics.size()));
	for (const FMaterialParamDesc* Param : Statics)
	{
		Hasher.AppendText(Param->Name);
		Hasher.AppendU32(static_cast<std::uint32_t>(Param->Type));
		Hasher.AppendBool(Param->DefaultBool);
	}
	return Hasher.Finalize128();
}

/// @brief The environment half of a key: feature level + coordinate convention + codegen versions.
[[nodiscard]] inline FMaterialHash128 ComputeMaterialEnvironmentHash(std::uint32_t FeatureLevel)
{
	FMaterialHasher Hasher;
	Hasher.AppendText("MahoMaterialEnvironment");
	Hasher.AppendU32(FeatureLevel);
	Hasher.AppendU32(KMaterialCoordinateConventionV1);
	Hasher.AppendU32(KMaterialCompilerVersion);
	Hasher.AppendU32(KMaterialTemplateVersion);
	return Hasher.Finalize128();
}

/// @brief Folds the render state a pipeline is created with into one 32-bit word (the PSO sub-key).
[[nodiscard]] inline std::uint32_t ComputeMaterialRenderStateHash(const FMaterialAsset& Master) noexcept
{
	std::uint32_t Hash = 2166136261u;
	const auto Mix = [&Hash](std::uint32_t Value) noexcept
	{
		Hash ^= Value;
		Hash *= 16777619u;
	};
	Mix(static_cast<std::uint32_t>(Master.BlendMode));
	Mix(static_cast<std::uint32_t>(Master.CullMode));
	Mix(Master.bTwoSided ? 1u : 0u);
	Mix(Master.bDepthTest ? 1u : 0u);
	Mix(Master.bDepthWrite ? 1u : 0u);
	Mix(Master.Outline.bEnabled ? 1u : 0u);
	// Folding the alpha clip threshold's BITS (not its float value) keeps the hash an integer decision.
	Mix(static_cast<std::uint32_t>(Master.AlphaClipValue * 10000.0f));
	return Hash;
}

/// @brief The Set 0 descriptor-binding counts ONE permutation declares.
struct FMaterialSet0BindingCounts
{
	std::uint32_t UniformBindings = 1u; ///< the shared `FMaterialFrameConstants` block (UBO 0)
	std::uint32_t SampledBindings = 0u; ///< 4 / 0 on Desktop / HighEnd, 5 on the compute pass
	std::uint32_t StorageBindings = 1u; ///< the unified `MaterialParamSSBO`
};

/// @brief Resolves the Set 0 binding counts of one pass (`bBindless` = the Set 1 table is in use).
///
/// ONE implementation for both sides of the split: the run time declares the counts when it creates the
/// pipeline, and the COOK records them into the `.mcmat` so a shipped build can create the very same
/// pipeline without ever emitting a shader. Two copies of this rule would be a descriptor-layout drift
/// that no test could see (the pipeline is still valid, it just binds a different table shape).
/// @note The compute (`MaterialShading`) pass declares FIVE sampled slots: `uSceneDepth` sits at
///       binding 8 (slot 4) next to the four material textures, while the raster passes declare the four.
[[nodiscard]] constexpr FMaterialSet0BindingCounts ResolveMaterialSet0BindingCounts(
	EMaterialPassType PassType, bool bBindless) noexcept
{
	FMaterialSet0BindingCounts Counts;
	Counts.UniformBindings = 1u;
	Counts.StorageBindings = 1u;
	Counts.SampledBindings = (PassType == EMaterialPassType::MaterialShading)
		? 5u
		: (bBindless ? 0u : 4u);
	return Counts;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The shader permutation key
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Everything that can change one compiled SPIR-V blob, in a cache-key-shaped struct.
///
/// Three hashes instead of one 5 000-field dump (UE `FMaterialShaderMapId`): the IR content, the STATIC
/// parameter values and the environment (feature level / coordinate convention / compiler version). Each
/// is hashed independently so a DDC dump can be enumerated by any one of them.
struct FMaterialShaderKey
{
	FMaterialHash128 IRHash{};          ///< the Master Material's canonical content hash
	FMaterialHash128 StaticParamHash{}; ///< the sorted STATIC SWITCH values only
	FMaterialHash128 EnvironmentHash{}; ///< feature level + coordinate convention + compiler/template

	EVertexFactoryType VertexFactoryType = EVertexFactoryType::LocalMesh;
	EMaterialPassType  PassType          = EMaterialPassType::MaterialShading;

	std::uint32_t FeatureLevel        = 0; ///< `ERHIFeatureLevel`
	std::uint32_t RenderStateHash     = 0; ///< blend / depth / cull / front-face / two-sided, folded
	std::uint32_t CompilerVersion     = KMaterialCompilerVersion;
	std::uint32_t TemplateVersion     = KMaterialTemplateVersion;
	std::uint32_t CoordinateConvention = KMaterialCoordinateConventionV1;

	/// @brief The single 128-bit identity of this permutation (what the DDC file is named after).
	[[nodiscard]] FMaterialHash128 ComputeKey() const noexcept
	{
		FMaterialHasher Hasher;
		Hasher.AppendU32(KMaterialCompilerVersion);
		Hasher.AppendText("MahoMaterialShaderKey");
		Hasher.AppendU64(IRHash.High);
		Hasher.AppendU64(IRHash.Low);
		Hasher.AppendU64(StaticParamHash.High);
		Hasher.AppendU64(StaticParamHash.Low);
		Hasher.AppendU64(EnvironmentHash.High);
		Hasher.AppendU64(EnvironmentHash.Low);
		Hasher.AppendU32(static_cast<std::uint32_t>(VertexFactoryType));
		Hasher.AppendU32(static_cast<std::uint32_t>(PassType));
		Hasher.AppendU32(FeatureLevel);
		Hasher.AppendU32(RenderStateHash);
		Hasher.AppendU32(CompilerVersion);
		Hasher.AppendU32(TemplateVersion);
		Hasher.AppendU32(CoordinateConvention);
		return Hasher.Finalize128();
	}

	[[nodiscard]] bool operator==(const FMaterialShaderKey&) const noexcept = default;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The expected-set descriptor (UE `FMaterialShaderMapLayoutCache`'s single-hash completeness check)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One expected permutation of a ShaderMap.
struct FMaterialShaderPermutationKey
{
	EVertexFactoryType VertexFactoryType = EVertexFactoryType::LocalMesh;
	EMaterialPassType  PassType          = EMaterialPassType::MaterialShading;

	[[nodiscard]] constexpr bool operator<(const FMaterialShaderPermutationKey& Rhs) const noexcept
	{
		if (PassType != Rhs.PassType)
		{
			return static_cast<std::uint32_t>(PassType) < static_cast<std::uint32_t>(Rhs.PassType);
		}
		return static_cast<std::uint32_t>(VertexFactoryType)
			< static_cast<std::uint32_t>(Rhs.VertexFactoryType);
	}

	[[nodiscard]] constexpr bool operator==(const FMaterialShaderPermutationKey& Rhs) const noexcept
	{
		return PassType == Rhs.PassType && VertexFactoryType == Rhs.VertexFactoryType;
	}
};

/// @brief The COMPLETE set of permutations a material must have, hashed once.
///
/// Loading a material's ShaderMap is then ONE comparison (`IsComplete(ContentHash)`) instead of N
/// "do I have this shader?" queries — the whole point of UE's layout cache, and the reason an incremental
/// load is O(1).
struct FMaterialShaderLayout
{
	FMaterialHash128 ExpectedSetHash{};
	/// @brief The material content hash this expected set was built FOR (so `IsComplete` can reject a
	///        layout that belongs to a different material, not merely a different permutation count).
	FMaterialHash128 ContentHash{};
	std::vector<FMaterialShaderPermutationKey> Permutations;

	/// @brief Recomputes `ExpectedSetHash` from the content hash + the (sorted, de-duplicated) list.
	void Rebuild(const FMaterialHash128& InContentHash = FMaterialHash128{})
	{
		ContentHash = InContentHash;
		std::sort(Permutations.begin(), Permutations.end());
		Permutations.erase(std::unique(Permutations.begin(), Permutations.end()), Permutations.end());
		ExpectedSetHash = ComputeExpectedSetHash(ContentHash);
	}

	/// @brief `true` when this expected set really describes `InContentHash`'s ShaderMap.
	[[nodiscard]] bool IsComplete(const FMaterialHash128& InContentHash) const
	{
		if (InContentHash != ContentHash || !ExpectedSetHash.IsValid())
		{
			return false;
		}
		return ComputeExpectedSetHash(InContentHash) == ExpectedSetHash;
	}

	/// @brief The single hash of `(content hash, permutation list)`.
	[[nodiscard]] FMaterialHash128 ComputeExpectedSetHash(const FMaterialHash128& InContentHash) const
	{
		FMaterialHasher Hasher;
		Hasher.AppendText("MahoMaterialShaderLayout");
		Hasher.AppendU64(InContentHash.High);
		Hasher.AppendU64(InContentHash.Low);
		const std::uint32_t Count = static_cast<std::uint32_t>(Permutations.size());
		Hasher.AppendU32(Count);
		for (const FMaterialShaderPermutationKey& Key : Permutations)
		{
			Hasher.AppendU32(static_cast<std::uint32_t>(Key.VertexFactoryType));
			Hasher.AppendU32(static_cast<std::uint32_t>(Key.PassType));
		}
		return Hasher.Finalize128();
	}
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) THE pruning matrix (the authoritative answer, header-only so a test grades the spec itself)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The `EMaterialUsageFlags` bit a vertex factory needs to be allowed at all.
[[nodiscard]] constexpr EMaterialUsageFlags GetVertexFactoryUsageFlag(EVertexFactoryType VFType) noexcept
{
	switch (VFType)
	{
	case EVertexFactoryType::LocalMesh:        return EMaterialUsageFlags::LocalMesh;
	case EVertexFactoryType::GpuDrivenCluster: return EMaterialUsageFlags::GpuDrivenCluster;
	case EVertexFactoryType::TerrainCdlod:     return EMaterialUsageFlags::Terrain;
	case EVertexFactoryType::FoliageInstanced: return EMaterialUsageFlags::Foliage;
	case EVertexFactoryType::WaterGerstner:    return EMaterialUsageFlags::Water;
	case EVertexFactoryType::SkinnedMesh:      return EMaterialUsageFlags::SkinnedMesh;
	case EVertexFactoryType::Count:            return EMaterialUsageFlags::None;
	}
	return EMaterialUsageFlags::None;
}

/// @brief `true` when the geometry source can render a shared PositionOnly depth / shadow PSO.
///
/// Only a mesh whose position comes from a plain vertex stream can: terrain reads a height map, foliage and
/// water carry a wind/wave WORLD POSITION OFFSET, and the GPU-driven pool quantises positions it has to
/// decode. (`EVertexFactoryType` capability table in `MATERIAL_SYSTEM_ARCHITECTURE.md` §4.2.)
[[nodiscard]] constexpr bool SupportsPositionOnlyStream(EVertexFactoryType VFType) noexcept
{
	return VFType == EVertexFactoryType::LocalMesh || VFType == EVertexFactoryType::GpuDrivenCluster;
}

/// @brief `true` when the geometry source can be rasterised into the VisBuffer (opaque / masked only).
[[nodiscard]] constexpr bool SupportsVisBuffer(EVertexFactoryType VFType) noexcept
{
	return VFType != EVertexFactoryType::WaterGerstner && VFType != EVertexFactoryType::Count;
}

/// @brief `true` when the geometry source can appear in the forward translucent queue.
[[nodiscard]] constexpr bool SupportsForwardTranslucent(EVertexFactoryType VFType) noexcept
{
	return VFType == EVertexFactoryType::LocalMesh || VFType == EVertexFactoryType::GpuDrivenCluster
		|| VFType == EVertexFactoryType::WaterGerstner || VFType == EVertexFactoryType::SkinnedMesh;
}

/// @brief `true` when the geometry source can be captured into the SurfaceCache mesh cards.
[[nodiscard]] constexpr bool SupportsSurfaceCacheCapture(EVertexFactoryType VFType) noexcept
{
	return VFType == EVertexFactoryType::LocalMesh || VFType == EVertexFactoryType::GpuDrivenCluster
		|| VFType == EVertexFactoryType::SkinnedMesh;
}

/// @brief `true` when the geometry source can bake into the runtime virtual texture pages.
[[nodiscard]] constexpr bool SupportsRvtBake(EVertexFactoryType VFType) noexcept
{
	return VFType == EVertexFactoryType::LocalMesh || VFType == EVertexFactoryType::TerrainCdlod;
}

/// @brief THE authoritative pruning decision for one `(material, VF, pass)` permutation.
///
/// Three gates, applied in this order (UE `MeshMaterialShader.cpp:187-224` +
/// `FMaterialShaderMapLayoutCache`):
///   1. **Usage admission** — a `.mmat` that never declared `UsageFlags::Terrain` can never produce a
///      `TerrainCdlod` variant, so the variant set is bounded by the AUTHOR, not by the renderer;
///   2. **Geometry capability** — a water mesh cannot be rasterised into the VisBuffer, a terrain cannot be
///      captured into a SurfaceCache card, and a GPU-driven pool cannot bake an RVT page;
///   3. **Pass x blend / feature** —
///      - `Opaque && !bUsesWPO`: `DepthOnly` / `ShadowDepth` / `VisBufferRaster` return **false**, because the
///        engine renders those with ONE shared PSO for every such material (zero per-material compile cost);
///      - `Masked || bUsesWPO`: they return `true` (an own variant is mandatory: alpha clip and a displacement
///        change the depth the shared PSO would write);
///      - `Translucent / Additive / PremultipliedAlpha`: `VisBufferRaster`, `MaterialShading`, `DepthOnly` and
///        `ShadowDepth` all return `false`; only `ForwardTranslucent` (and an optional SurfaceCache) remains;
///      - `OutlinePass`: only when `Outline.bEnabled`;
///      - `RvtBake`: only when `UsageFlags::RvtBake` is set;
///      - `MobileForward` / `RayTracingHitGroup`: reserved, never compiled today.
///
/// @param Master   The Master Material (blend mode, usage flags, outline, shading model).
/// @param Analysis The analyzer's product (WPO / masked / PDO flags).
/// @param VFType   The geometry source.
/// @param PassType The pass.
/// @return `true` when the renderer may ever ask for this permutation (and the compiler must therefore
///         produce it).
[[nodiscard]] inline bool ShouldCompileMaterialPermutation(const FMaterialAsset& Master,
	const FMaterialStaticAnalysisResult& Analysis, EVertexFactoryType VFType,
	EMaterialPassType PassType) noexcept
{
	// ── Gate 0: a reserved / malformed axis never compiles ──────────────────────────────────────────
	if (VFType == EVertexFactoryType::Count || PassType == EMaterialPassType::Count)
	{
		return false;
	}
	if (PassType == EMaterialPassType::MobileForward || PassType == EMaterialPassType::RayTracingHitGroup)
	{
		return false;
	}
	// A post-process / decal / UI domain has no 3D geometry at all.
	if (Master.Domain != EMaterialDomainType::Surface)
	{
		return false;
	}

	// ── Gate 1: UsageFlags admission ────────────────────────────────────────────────────────────────
	if (!HasMaterialUsageFlag(Master.UsageFlags, GetVertexFactoryUsageFlag(VFType)))
	{
		return false;
	}

	const bool bTranslucent = Master.IsTranslucent();
	const bool bMasked      = Master.BlendMode == EMaterialBlendModeType::Masked
		|| Analysis.bIsMasked;
	// A world-position offset or a pixel depth offset means the material WRITES geometry the shared depth
	// pass would not reproduce, so it always needs its own depth / shadow / VisBuffer variant.
	const bool bHasGeometryWrites = Analysis.bUsesWPO || Analysis.bUsesPixelDepthOffset;

	// ── Gate 2 + 3: per pass ───────────────────────────────────────────────────────────────────────
	switch (PassType)
	{
	case EMaterialPassType::DepthOnly:
	case EMaterialPassType::ShadowDepth:
	{
		if (bTranslucent)
		{
			// A translucent material has no depth prepass and is not a shadow caster in this pipeline.
			return false;
		}
		if (PassType == EMaterialPassType::ShadowDepth && !Master.bCastShadow)
		{
			return false;
		}
		// The shared PositionOnly PSO covers `Opaque && !WPO && !PDO` on a position-only-capable mesh.
		if (!bMasked && !bHasGeometryWrites && SupportsPositionOnlyStream(VFType))
		{
			return false;
		}
		return true;
	}

	case EMaterialPassType::VisBufferRaster:
	{
		if (bTranslucent || !SupportsVisBuffer(VFType))
		{
			return false;
		}
		if (!bMasked && !bHasGeometryWrites)
		{
			// Shared opaque VisBuffer PSO: the blend mode alone decides, and it is Opaque here.
			return false;
		}
		return true;
	}

	case EMaterialPassType::MaterialShading:
	{
		// The tile-binned resolve only ever shades what the VisBuffer rasterised.
		if (bTranslucent || !SupportsVisBuffer(VFType))
		{
			return false;
		}
		return true;
	}

	case EMaterialPassType::ForwardTranslucent:
		return bTranslucent && SupportsForwardTranslucent(VFType);

	case EMaterialPassType::OutlinePass:
		return Master.Outline.bEnabled && Master.Outline.WidthMeters > 0.0f
			&& SupportsVisBuffer(VFType);

	case EMaterialPassType::SurfaceCacheCapture:
	{
		if (bTranslucent)
		{
			// The card capture needs a single opaque depth; a translucent slice would double-count.
			return false;
		}
		return HasMaterialUsageFlag(Master.UsageFlags, EMaterialUsageFlags::SurfaceCache)
			&& SupportsSurfaceCacheCapture(VFType);
	}

	case EMaterialPassType::RvtBake:
		return HasMaterialUsageFlag(Master.UsageFlags, EMaterialUsageFlags::RvtBake)
			&& SupportsRvtBake(VFType);

	default:
		return false;
	}
}

/// @brief Enumerates the COMPLETE expected permutation set of a material (deterministically ordered).
///
/// The order is `(PassType, VertexFactoryType)` ascending, which is what `FMaterialShaderLayout::Rebuild`
/// assumes, so the same material always produces the same `ExpectedSetHash`.
[[nodiscard]] inline FMaterialShaderLayout EnumerateMaterialShaderLayout(const FMaterialAsset& Master,
	const FMaterialStaticAnalysisResult& Analysis, const FMaterialHash128& ContentHash = FMaterialHash128{})
{
	FMaterialShaderLayout Layout;
	for (std::uint32_t PassIndex = 0; PassIndex < static_cast<std::uint32_t>(EMaterialPassType::Count);
		++PassIndex)
	{
		const auto PassType = static_cast<EMaterialPassType>(PassIndex);
		for (std::uint32_t VFIndex = 0; VFIndex < static_cast<std::uint32_t>(EVertexFactoryType::Count);
			++VFIndex)
		{
			const auto VFType = static_cast<EVertexFactoryType>(VFIndex);
			if (ShouldCompileMaterialPermutation(Master, Analysis, VFType, PassType))
			{
				FMaterialShaderPermutationKey Key;
				Key.VertexFactoryType = VFType;
				Key.PassType          = PassType;
				Layout.Permutations.push_back(Key);
			}
		}
	}
	Layout.Rebuild(ContentHash);
	return Layout;
}

} // namespace Maho
