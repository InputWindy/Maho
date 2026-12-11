/// @file
/// @brief `IMaterialCompiler` -- the public contract of the `MaterialCompiler` (`TYPE Compiler`) module:
///        turn a source `.mmat` into a cooked `FMaterialCooked` record and/or a `.mcmat` image.
///
/// ## HARD RULE: a `TYPE Runtime` target may never include this header
///
/// Same rule (and the same configure-time gate, `maho_finalize_module_manifest()`) as
/// `ShaderCompiler/IShaderProgramCompiler.h`. A Runtime module that could see this header could also link
/// the compiler, and then "the compiler is absent from a shipped build" would be prose instead of a build
/// fact. `Material` (`TYPE Runtime`) reaches the compiler ONLY through the reverse-registered
/// `IMaterialFallbackCompiler` in `Material/IMaterial.h`.
///
/// The one legitimate consumer besides the module itself is a BUILD-TIME TOOL: `Tools/MahoShaderCook`
/// (M4) resolves this service anonymously (`Maho::GetMaterialCompiler()`) and drives
/// `--content-dir` with it, and `Samples/Sandbox` includes this header by RELATIVE path to grade the cook
/// in-process (zero link, zero include path -- exactly how it already reaches `ShaderProgramCacheCore.h`).
///
/// ## What a cook is, and what it is NOT
///
/// ```text
///   .mmat (Master + resolved .mmatlayer stack)
///        │  AnalyzeMaterialAsset        -> usage flags / frozen layout / canonical content hash
///        │  EnumerateMaterialShaderLayout -> every legal (pass, vertex factory) permutation
///        │  EmitMaterialShaders         -> complete GLSL per stage
///        │  IShaderProgramCompiler::CompileGlsl -> FProgramKey + SPIR-V (the ONE ShaderDDC)
///        ▼
///   FMaterialCooked  ──SerializeMaterialCooked──►  .mcmat (MHMC v1)
///   FMaterialCompiledBlob[]  ──►  MHSL ShaderLibrary.bin (the ONE bytecode container)
/// ```
///
/// A cook does NOT write the shader library (that is `MahoShaderCook`'s job: it merges these blobs with
/// the built-in programs and de-duplicates by `FProgramKey`), and it never creates a pipeline, never
/// uploads a parameter and never registers anything in a runtime registry. Those are the Runtime's, and
/// keeping them out of here is what lets two cooks run on two machines and produce byte-identical files.
///
/// ## Determinism (an R0 requirement, not a nicety)
///
/// The same Master + the same resolved layers + the same platform set MUST produce the same
/// `FMaterialCooked` and the same `.mcmat` bytes on every run and every machine:
///   - the permutation enumeration is the ABI's own sort (`(PassType, VertexFactoryType)`);
///   - the layout is the frozen `(SpaceType, Name)` order;
///   - the platform table is emitted in ascending `EShaderPlatformType` order;
///   - a `FProgramKey` is a pure function of the assembled GLSL, which is a pure function of the input.
/// `Samples/Sandbox/Private/M3_MaterialSplitTests.h` cooks one material twice and compares bytes.
#pragma once

#include <Material/MaterialCookedFormat.h>
#include <Material/MaterialIR.h>
#include <Material/MaterialParamLayout.h>
#include <Material/MaterialTypes.h>

#include <Shader/ShaderPlatform.h>

#include <Core/Module/ServiceRegistry.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace Maho
{

/// @brief The cook service implemented by the anonymous `MaterialCompiler.dll` plugin.
///
/// Both entry points are TOTAL: an illegal material, an empty platform set or a failing `shaderc`
/// invocation returns `false` with a mapped diagnostic, never a crash and never a half-written record.
class IMaterialCompiler
{
public:
	virtual ~IMaterialCompiler() = default;

	/// @brief Cooks ONE Master Material into an in-memory record plus the SPIR-V blobs behind its keys.
	///
	/// @param Master         The source Master Material (its `Params` / `Layers` / code blocks are inputs).
	/// @param Layers         The RESOLVED layer assets, in `Master.Layers` order (nulls allowed).
	/// @param Platforms      The platforms to bake. EMPTY is refused: a record no platform can use is a
	///                       cook bug, not a valid artefact.
	/// @param OutCooked      The record (`Platforms` ascending, passes ascending).
	/// @param OutCompiledBlobs One blob per `(platform, stage, key)`; append-only, intended for `MHSL`.
	/// @param OutDiag        Optional: the mapped compiler/sandbox diagnostic on failure.
	[[nodiscard]] virtual bool CookMaterialToRecord(const FMaterialAsset& Master,
		std::span<const FMaterialLayerAsset* const> Layers,
		std::span<const EShaderPlatformType> Platforms, FMaterialCooked& OutCooked,
		std::vector<FMaterialCompiledBlob>& OutCompiledBlobs,
		FMaterialCompileDiagnostic* OutDiag = nullptr) = 0;

	/// @brief `CookMaterialToRecord` PLUS the serialized `.mcmat` image (one call, no double cook).
	///
	/// The bytes are exactly `SerializeMaterialCooked(OutCooked)`, so a caller can verify its own record
	/// against the file it is about to write without a second enumeration (and therefore without a second
	/// chance for the two to disagree).
	[[nodiscard]] virtual bool CookMaterialToBytes(const FMaterialAsset& Master,
		std::span<const FMaterialLayerAsset* const> Layers,
		std::span<const EShaderPlatformType> Platforms, std::vector<std::byte>& OutMcmatBytes,
		std::vector<FMaterialCompiledBlob>& OutCompiledBlobs,
		FMaterialCompileDiagnostic* OutDiag = nullptr) = 0;
};

/// @brief Anonymous cross-DLL lookup of the cook service (`nullptr` in a process without the compiler DLL).
[[nodiscard]] inline IMaterialCompiler* GetMaterialCompiler() noexcept
{
	return GetService<IMaterialCompiler>();
}

} // namespace Maho