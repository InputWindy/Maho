/// @file
/// @brief The material static analyzer: the sandbox that rejects hostile author GLSL, the usage/feature scan
///        that produces every compile-time flag, the FROZEN parameter layout and the canonical content hash.
///
/// The analyzer is a pure CPU pass with no GPU and no `IRenderService`: it is what `RegisterMaterial`,
/// `AnalyzeMaterial`, `CompileCheck` and an Agent's `material.compile_check` all run first. Its output
/// (`FMaterialStaticAnalysisResult` + `FMaterialParamLayout` + the content hash) is a COMPILATION PRODUCT:
/// it decides which permutations exist, which vertex streams are bound, how many UV interpolators the
/// vertex shader emits, and which DDC bucket the SPIR-V lands in.
#pragma once

#include <Material/IMaterial.h>
#include <Material/MaterialIR.h>
#include <Material/MaterialParamLayout.h>
#include <Material/MaterialShaderABI.h>
#include <Material/MaterialTypes.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Maho::MaterialDetail
{

/// @brief The complete product of one analysis pass.
struct FAnalysisOutput
{
	FMaterialStaticAnalysisResult Analysis{};
	FMaterialParamLayout         Layout{};
	FMaterialCompileDiagnostic   Diagnostic{};
	bool                         bSuccess = false;
};

/// @brief Scans ONE sandboxed code block for the six forbidden constructs.
///
/// The forbidden set is a SECURITY boundary, not style policing: `layout(` would let an author rebind a
/// descriptor and break the frozen Set 0 contract, `void main` / `#version` / `#extension` would let author
/// code replace the whole shader (and the GLSL version the emitter guarantees), `gl_FragColor` writes a
/// removed built-in, and a bare `discard` desynchronises the VisBuffer / depth prepass (alpha must go
/// through `surf.Opacity` + `BlendMode::Masked`).
///
/// `//`-comments are stripped before matching, so a comment may legitimately MENTION `discard`.
/// @param Section The section name reported on a hit (`"SurfaceCode"` / ...).
/// @param Code    The author's function body.
/// @param OutDiag Receives `Section` + the 1-based `Line` of the first hit.
/// @return `true` when the block is clean.
[[nodiscard]] bool ValidateSandboxedCode(std::string_view Section, std::string_view Code,
	FMaterialCompileDiagnostic& OutDiag);

/// @brief Runs the whole analysis: sandbox -> feature flags -> usage checks -> frozen layout -> hashes.
///
/// @param Master The Master Material.
/// @param Layers The resolved layer assets, in `Master.Layers` order (may be empty or contain nulls).
/// @param Out    Receives the flags, the layout and — on failure — the precise diagnostic.
/// @return `true` when the material is legal.
[[nodiscard]] bool AnalyzeMaterialAsset(const FMaterialAsset& Master,
	const std::vector<const FMaterialLayerAsset*>& Layers, FAnalysisOutput& Out);

/// @brief The canonical IR content hash: deterministic over a SORTED schema (declaration order is irrelevant).
///
/// What participates: the version, the domain / blend / shading / cull flags, the usage flags, the outline
/// descriptor, the layer stack's blend TYPES (never its weights — those are values), the sorted parameter
/// schema (name / type / space / defaults), the three author code blocks and the sandbox flags.
/// What does NOT: any instance value, any container capacity, any pointer, any `typeid`.
[[nodiscard]] FMaterialHash128 ComputeMaterialIrHash(const FMaterialAsset& Master,
	const FMaterialStaticAnalysisResult& Analysis, const FMaterialParamLayout& Layout);

/// @brief The hash of the STATIC SWITCH values alone (the only value set that can force a recompile).
///
/// M3 / F6.3: the three key hashes MOVED to `Material/MaterialShaderABI.h`
/// (`ComputeMaterialStaticParamHash` / `ComputeMaterialEnvironmentHash` / `ComputeMaterialRenderStateHash`),
/// because `Material` (`TYPE Runtime`) still keys its permutation table on them and must do so with no
/// compiler in the process. Their bodies are unchanged; this header keeps no copy, so there is exactly ONE
/// implementation of each and a cooked material's job identity can never drift from a source one's.

/// @brief `true` when the material's `.mmatlayer` stack is legal (count, duplicates, unknown guids).
[[nodiscard]] bool ValidateLayerStack(const FMaterialAsset& Master, std::string& OutError);

} // namespace Maho::MaterialDetail
