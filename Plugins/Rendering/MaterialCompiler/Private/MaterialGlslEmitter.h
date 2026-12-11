/// @file
/// @brief The GLSL 460 emitter: `(Master Material, VertexFactory, Pass, bindless?)` -> complete, legal
///        vertex / fragment / compute source.
///
/// The emitter is a pure TEXT transform: it has no GPU, no device and no `shaderc`. That separation is what
/// lets `CompileCheck` run inside a cook process (and inside an Agent's `material.compile_check`), and it is
/// why the SPIR-V bridge is one `IShaderProgramCompiler::CompileGlsl` call in the translation unit that owns
/// it rather than a link-time dependency of this one.
///
/// M3 / F6.3 moved this file (with `MaterialStaticAnalyzer`, `MaterialTemplate`, `MaterialCpuMath` and
/// `MaterialShadersCommon`) out of `Plugins/Rendering/Material` into `Plugins/Rendering/MaterialCompiler` (`TYPE Compiler`):
/// `Material.dll` keeps a registry + an SSBO ring + a PSO cache and ships no emitter, no analyzer and no
/// GLSL. Nothing about the emitted BYTES changed -- that is an R0 requirement, graded byte for byte by
/// `Samples/Sandbox/Private/M3_MaterialSplitTests.h`.
///
/// Assembly order (load-bearing):
/// ```text
///   #version 460 (+ bindless extensions)
///   [descriptor declarations: uFrame (UBO 0), uMaterial (SSBO 12), uPush, textures]
///   [the // ── user parameter macros ──                    PARAM_<Name> -> MahoParamComp(...)
///   [MaterialShadersCommon.h  (the whole distilled library)]
///   [the user's SurfaceCode / VertexOffsetCode / CustomLightingCode, each behind its #line base]
///   [the built-in default surface builder]
///   [main() for this pass]
/// ```
#pragma once

#include <Material/MaterialIR.h>
#include <Material/MaterialParamLayout.h>
#include <Material/MaterialShaderABI.h>
#include <Material/MaterialTypes.h>

#include <Shader/ShaderPlatform.h>

#include <string>
#include <string_view>
#include <vector>

namespace Maho::MaterialDetail
{

/// @brief Everything one emission depends on.
struct FEmitRequest
{
	const FMaterialAsset*              Master   = nullptr;
	const FMaterialStaticAnalysisResult* Analysis = nullptr;
	const FMaterialParamLayout*        Layout   = nullptr;

	EVertexFactoryType VFType   = EVertexFactoryType::LocalMesh;
	EMaterialPassType  PassType = EMaterialPassType::MaterialShading;

	/// @brief `true` = Set 1 bindless table (HighEnd); `false` = Set 0 slots 4..7 (Desktop fallback).
	bool bBindless = false;

	/// @brief The name `shaderc` prints in every diagnostic (`"<DebugName>.frag:10001: ..."`).
	std::string DebugName;
};

/// @brief The generated source of ONE stage.
struct FEmitStage
{
	std::string Source;
	bool        bPresent = false;
};

/// @brief The generated source of a whole permutation.
struct FEmitResult
{
	FEmitStage Vertex;
	FEmitStage Fragment;
	FEmitStage Compute;
	FMaterialCompileDiagnostic Diagnostic;
	bool bSuccess = false;
};

/// @brief Generates every stage this `(material, VF, pass)` permutation needs.
/// @return `false` (with `Diagnostic` filled) when the material is not legal for that combination.
[[nodiscard]] bool EmitMaterialShaders(const FEmitRequest& Request, FEmitResult& Out);

/// @brief Generates exactly ONE stage (what the line-mapping test and the async job both use).
/// @param OutSource Receives the source; cleared when the permutation has no such stage.
[[nodiscard]] bool EmitMaterialStage(const FEmitRequest& Request, EShaderStageType Stage,
	std::string& OutSource, FMaterialCompileDiagnostic& OutDiag);

/// @brief `true` when `(VF, pass)` has a compute stage (only `MaterialShading` does).
[[nodiscard]] bool PassHasComputeStage(EMaterialPassType PassType) noexcept;

/// @brief `true` when the pass writes a colour target (and therefore needs a fragment stage).
[[nodiscard]] bool PassHasFragmentStage(EMaterialPassType PassType) noexcept;

/// @brief The set of stages a pass needs, in the order the governor compiles them.
[[nodiscard]] std::vector<EShaderStageType> GetPassStages(EMaterialPassType PassType);

} // namespace Maho::MaterialDetail
