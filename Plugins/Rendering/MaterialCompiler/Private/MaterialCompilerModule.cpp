/// @file
/// @brief Anonymous `MaterialCompiler.dll` (`TYPE Compiler`): the ONE home of the material GLSL emitter, the
///        static analyzer, the named-parameter template engine, the CPU-math oracle and the two fallback
///        stages -- plus the `.mcmat` cook that turns a source `.mmat` into a cooked record.
///
/// ## The split this module completes (M3 / F6.3)
///
/// ```
///   Material (Runtime, ships)          MaterialCompiler (Compiler, dev/editor only)
///   ─────────────────────────          ────────────────────────────────────────────
///   registry / instances / SSBO        static analyzer + sandbox
///   PSO cache / parameter upload       GLSL 460 emitter (7 models x 10 passes x 6 VFs)
///   .mcmat decoding + validation       named-parameter template + #line diagnostic mapping
///   fallback PSO from the library      CPU-math reference battery
///   reverse-registered callback ──────► the two fallback stages (ShaderCatalog)
///                                      .mcmat bake + SPIR-V blobs
/// ```
///
/// The dependency runs ONE way. This module includes `Material/IMaterial.h` and registers itself into the
/// Runtime service at `Startup()`; `Material` never names this target, its `.Interfaces` or any symbol of
/// this DLL (`maho_finalize_module_manifest()` enforces that at CONFIGURE time, so "the compiler is absent
/// from a ship" is a build fact rather than a promise).
///
/// ## Two services, one object
///
/// `IMaterialCompiler` is what a COOK calls (`MahoShaderCook --content-dir`, the Sandbox). It is not a
/// callback: a tool resolves it and drives it. `IMaterialFallbackCompiler` is the reverse-registered
/// callback `Material` uses when it must serve a SOURCE material in a dev process. One object implements
/// both because they share the analyzer, the emitter and the layout -- and because the moment the
/// callback is unregistered, the module is unloading.
///
/// ## What this module deliberately does NOT do
///
/// No runtime registry, no parameter upload, no PSO creation, no GPU object of any kind: `dumpbin
/// /DEPENDENTS MaterialCompiler.dll` names `MahoCore` + the CRT, and every device-shaped thing lives on
/// the other side of the split.
#include <MaterialCompiler/IMaterialCompiler.h>

#include <Material/IMaterial.h>
#include <Material/MaterialCookedFormat.h>
#include <Material/MaterialIR.h>
#include <Material/MaterialParamLayout.h>
#include <Material/MaterialShaderABI.h>
#include <Material/MaterialTypes.h>

#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Shader/IShaderProgramLibrary.h>
#include <Shader/ShaderPlatform.h>
#include <ShaderCompiler/IShaderProgramCompiler.h>

#include "MaterialCpuMath.h"
#include "MaterialGlslEmitter.h"
#include "MaterialStaticAnalyzer.h"
#include "MaterialTemplate.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho::MaterialCompiler
{

namespace
{

/// @brief `shaderc`'s stage suffix -- the mapper parses it back off the compiler's own log lines.
[[nodiscard]] const char* ShaderFileSuffix(EShaderStageType Stage) noexcept
{
	switch (Stage)
	{
	case EShaderStageType::Vertex:   return ".vert";
	case EShaderStageType::Fragment: return ".frag";
	case EShaderStageType::Compute:  return ".comp";
	}
	return ".glsl";
}

/// @brief The `Section` name reported for a failure inside the fixed emitter (not in author code).
inline constexpr const char* KTemplateSectionName = "Template";

/// @brief Fills `OutDiag` with a template-level refusal (no author line to blame).
void SetTemplateRefusal(FMaterialCompileDiagnostic* OutDiag, std::string Message)
{
	if (OutDiag == nullptr)
	{
		return;
	}
	*OutDiag = FMaterialCompileDiagnostic{};
	OutDiag->bSuccess = false;
	OutDiag->Section  = KTemplateSectionName;
	OutDiag->Message  = std::move(Message);
}

/// @brief The authored default of ONE parameter descriptor (`FMaterialParamDefault`).
[[nodiscard]] FMaterialParamDefault MakeParamDefault(const FMaterialParamDesc& Param) noexcept
{
	FMaterialParamDefault Default;
	Default.DefaultFloat4 = Param.DefaultFloat4;
	Default.DefaultInt    = Param.DefaultInt;
	Default.DefaultBool   = Param.DefaultBool;
	return Default;
}

/// @brief Finds the AUTHORED default of one frozen slot name (`<Param>` or `"<Layer>.<Param>"`).
///
/// The naming rule is the layout pass's own (`ComputeMaterialParamLayout`): a master parameter keeps its
/// name, a layer parameter is prefixed with `"<LayerName>."`. Resolving the default by the SAME name is
/// what makes a cooked material's instances start from exactly the values the author wrote -- the cook
/// must not invent a second addressing scheme.
[[nodiscard]] bool FindAuthoredDefault(const FMaterialAsset& Master,
	const std::vector<const FMaterialLayerAsset*>& Layers, std::string_view SlotName,
	FMaterialParamDefault& OutDefault)
{
	for (const FMaterialParamDesc& Param : Master.Params)
	{
		if (!Param.bDeprecated && Param.Name == SlotName)
		{
			OutDefault = MakeParamDefault(Param);
			return true;
		}
	}
	for (const FMaterialLayerAsset* Layer : Layers)
	{
		if (Layer == nullptr || Layer->Name.empty())
		{
			continue;
		}
		const std::string Prefix = Layer->Name + ".";
		if (SlotName.size() <= Prefix.size()
			|| SlotName.compare(0u, Prefix.size(), Prefix) != 0)
		{
			continue;
		}
		const std::string_view Local = SlotName.substr(Prefix.size());
		for (const FMaterialParamDesc& Param : Layer->Params)
		{
			if (!Param.bDeprecated && Param.Name == Local)
			{
				OutDefault = MakeParamDefault(Param);
				return true;
			}
		}
	}
	return false;
}

/// @brief `true` when a blob for `Key` is already in `Blobs` (the cook de-duplicates before the writer).
[[nodiscard]] bool HasBlob(const std::vector<FMaterialCompiledBlob>& Blobs, const FProgramKey& Key) noexcept
{
	for (const FMaterialCompiledBlob& Blob : Blobs)
	{
		if (Blob.Key == Key)
		{
			return true;
		}
	}
	return false;
}

} // namespace

/// @brief The anonymous `MaterialCompiler` module: `IModule` lifecycle + `IMaterialCompiler` +
///        `IMaterialFallbackCompiler`.
class FMaterialCompilerModule final
	: public Maho::IModule
	, public Maho::IMaterialCompiler
	, public Maho::IMaterialFallbackCompiler
{
public:
	FMaterialCompilerModule()           = default;
	~FMaterialCompilerModule() override = default;

	FMaterialCompilerModule(const FMaterialCompilerModule&)            = delete;
	FMaterialCompilerModule& operator=(const FMaterialCompilerModule&) = delete;

	// ── IModule ───────────────────────────────────────────────────────────────────────────
	bool Startup(FModuleContext& Context) override;
	void Shutdown(FModuleContext& Context) override;

	// ── IMaterialCompiler: the cook (no GPU, no registry, no device) ───────────────────────
	bool CookMaterialToRecord(const FMaterialAsset& Master,
		std::span<const FMaterialLayerAsset* const> Layers,
		std::span<const EShaderPlatformType> Platforms, FMaterialCooked& OutCooked,
		std::vector<FMaterialCompiledBlob>& OutCompiledBlobs,
		FMaterialCompileDiagnostic* OutDiag) override;

	bool CookMaterialToBytes(const FMaterialAsset& Master,
		std::span<const FMaterialLayerAsset* const> Layers,
		std::span<const EShaderPlatformType> Platforms, std::vector<std::byte>& OutMcmatBytes,
		std::vector<FMaterialCompiledBlob>& OutCompiledBlobs,
		FMaterialCompileDiagnostic* OutDiag) override;

	// ── IMaterialFallbackCompiler: what the Runtime may ask for ────────────────────────────
	bool AnalyzeAndBuildLayout(const FMaterialAsset& Master,
		std::span<const FMaterialLayerAsset* const> Layers, FMaterialStaticAnalysisResult& OutAnalysis,
		FMaterialParamLayout& OutLayout, FMaterialHash128& OutContentHash,
		FMaterialCompileDiagnostic* OutDiag) override;

	bool EmitGlsl(const FMaterialAsset& Master, const FMaterialStaticAnalysisResult& Analysis,
		const FMaterialParamLayout& Layout, EVertexFactoryType VFType, EMaterialPassType PassType,
		bool bBindless, std::string_view DebugName, FMaterialCompiledPass& OutPass,
		FMaterialCompileDiagnostic* OutDiag) override;

	bool EmitAndCompilePass(const FMaterialAsset& Master,
		const FMaterialStaticAnalysisResult& Analysis, const FMaterialParamLayout& Layout,
		EVertexFactoryType VFType, EMaterialPassType PassType, bool bBindless,
		EShaderPlatformType Platform, std::string_view DebugName, FMaterialCompiledPass& OutPass,
		FMaterialCompileDiagnostic* OutDiag) override;

	bool RunCpuMathSelfTest(std::string& OutReport, std::uint32_t& OutFailures) override;

	bool MapCompilerDiagnostic(std::string_view RawCompilerLog, std::string_view ShaderName,
		FMaterialCompileDiagnostic& OutDiag) override;

private:
	/// @brief Emits (and, when `bCompile`, compiles) ONE permutation into `OutPass`.
	[[nodiscard]] bool EmitPass(const FMaterialAsset& Master,
		const FMaterialStaticAnalysisResult& Analysis, const FMaterialParamLayout& Layout,
		EVertexFactoryType VFType, EMaterialPassType PassType, bool bBindless,
		EShaderPlatformType Platform, std::string_view DebugName, bool bCompile,
		FMaterialCompiledPass& OutPass, FMaterialCompileDiagnostic* OutDiag);

	/// @brief Bakes every legal permutation of `Master` for ONE platform.
	///
	/// `Layers` is NOT a parameter: a layer's parameters are already flattened into the frozen `Layout`
	/// (with their `"<Layer>.<Param>"` names) and the emitter never reads a layer ASSET, so passing them
	/// would be an unused argument that invites a future caller to believe the cook re-reads source code.
	[[nodiscard]] bool CookPlatform(const FMaterialAsset& Master,
		const MaterialDetail::FAnalysisOutput& Analysis, EShaderPlatformType Platform,
		FMaterialCookedPlatformEntry& OutEntry, std::vector<FMaterialCompiledBlob>& OutBlobs,
		FMaterialCompileDiagnostic* OutDiag);

	bool                                bRegisteredCompiler = false;
	bool                                bRegisteredFallback = false;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FMaterialCompilerModule::Startup(FModuleContext& Context)
{
	IMaterialService* const Material = GetMaterialService();
	if (Material == nullptr)
	{
		// `Material` is a declared module dependency, so this can only mean a corrupted install batch.
		MAHO_LOG_ERROR("MaterialCompiler",
			"the IMaterialService is not installed: `Material` must be loaded before this module");
		return false;
	}

	if (!Context.Services.Register<IMaterialCompiler>(static_cast<IMaterialCompiler*>(this)))
	{
		MAHO_LOG_ERROR("MaterialCompiler", "the IMaterialCompiler slot was already taken");
		return false;
	}
	bRegisteredCompiler = true;

	// THE dependency inversion, in one line: the Runtime learns about this compiler by a callback it
	// declares itself, never by a link edge or an `#ifdef`.
	if (!Material->RegisterFallbackCompiler(static_cast<IMaterialFallbackCompiler*>(this)))
	{
		MAHO_LOG_ERROR("MaterialCompiler",
			"the material service refused the fallback registration (another compiler is already registered)");
		(void)Context.Services.Unregister<IMaterialCompiler>(static_cast<IMaterialCompiler*>(this));
		bRegisteredCompiler = false;
		return false;
	}
	bRegisteredFallback = true;

	MAHO_LOG_INFO("MaterialCompiler",
		"installed: static analyzer + GLSL 460 emitter (compiler v{}, template v{}) + CPU math oracle; "
		"reverse-registered into IMaterialService (source `.mmat` and `.mcmat` cooking are available)",
		KMaterialCompilerVersion, KMaterialTemplateVersion);
	return true;
}

void FMaterialCompilerModule::Shutdown(FModuleContext& Context)
{
	if (bRegisteredFallback)
	{
		IMaterialService* const Material = GetMaterialService();
		if (Material != nullptr)
		{
			(void)Material->UnregisterFallbackCompiler(static_cast<IMaterialFallbackCompiler*>(this));
		}
		bRegisteredFallback = false;
	}
	if (bRegisteredCompiler)
	{
		(void)Context.Services.Unregister<IMaterialCompiler>(static_cast<IMaterialCompiler*>(this));
		bRegisteredCompiler = false;
	}
	MAHO_LOG_INFO("MaterialCompiler", "uninstalled: the fallback callback is withdrawn, the emitter is gone");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// IMaterialFallbackCompiler -- the dev / editor path a source `.mmat` takes
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FMaterialCompilerModule::AnalyzeAndBuildLayout(const FMaterialAsset& Master,
	std::span<const FMaterialLayerAsset* const> Layers, FMaterialStaticAnalysisResult& OutAnalysis,
	FMaterialParamLayout& OutLayout, FMaterialHash128& OutContentHash,
	FMaterialCompileDiagnostic* OutDiag)
{
	if (OutDiag != nullptr)
	{
		*OutDiag = FMaterialCompileDiagnostic{};
	}

	const std::vector<const FMaterialLayerAsset*> Resolved(Layers.begin(), Layers.end());
	MaterialDetail::FAnalysisOutput Analysis;
	if (!MaterialDetail::AnalyzeMaterialAsset(Master, Resolved, Analysis))
	{
		if (OutDiag != nullptr)
		{
			*OutDiag = Analysis.Diagnostic;
		}
		return false;
	}

	OutAnalysis     = Analysis.Analysis;
	OutLayout       = Analysis.Layout;
	OutContentHash  = MaterialDetail::ComputeMaterialIrHash(Master, Analysis.Analysis, Analysis.Layout);
	if (OutDiag != nullptr)
	{
		OutDiag->bSuccess = true;
	}
	return true;
}

bool FMaterialCompilerModule::EmitGlsl(const FMaterialAsset& Master,
	const FMaterialStaticAnalysisResult& Analysis, const FMaterialParamLayout& Layout,
	EVertexFactoryType VFType, EMaterialPassType PassType, bool bBindless, std::string_view DebugName,
	FMaterialCompiledPass& OutPass, FMaterialCompileDiagnostic* OutDiag)
{
	// A pure emission: no platform is needed because nothing is compiled, which is exactly why an Agent
	// can lint a whole library with no device and no `shaderc` invocation.
	return EmitPass(Master, Analysis, Layout, VFType, PassType, bBindless,
		EShaderPlatformType::Vulkan11, DebugName, /*bCompile=*/false, OutPass, OutDiag);
}

bool FMaterialCompilerModule::EmitAndCompilePass(const FMaterialAsset& Master,
	const FMaterialStaticAnalysisResult& Analysis, const FMaterialParamLayout& Layout,
	EVertexFactoryType VFType, EMaterialPassType PassType, bool bBindless,
	EShaderPlatformType Platform, std::string_view DebugName, FMaterialCompiledPass& OutPass,
	FMaterialCompileDiagnostic* OutDiag)
{
	return EmitPass(Master, Analysis, Layout, VFType, PassType, bBindless, Platform, DebugName,
		/*bCompile=*/true, OutPass, OutDiag);
}

bool FMaterialCompilerModule::EmitPass(const FMaterialAsset& Master,
	const FMaterialStaticAnalysisResult& Analysis, const FMaterialParamLayout& Layout,
	EVertexFactoryType VFType, EMaterialPassType PassType, bool bBindless,
	EShaderPlatformType Platform, std::string_view DebugName, bool bCompile,
	FMaterialCompiledPass& OutPass, FMaterialCompileDiagnostic* OutDiag)
{
	OutPass = FMaterialCompiledPass{};
	OutPass.VertexFactoryType = VFType;
	OutPass.PassType          = PassType;
	OutPass.bBindless         = bBindless;
	OutPass.Bindings          = ResolveMaterialSet0BindingCounts(PassType, bBindless);
	if (OutDiag != nullptr)
	{
		*OutDiag = FMaterialCompileDiagnostic{};
	}

	MaterialDetail::FEmitRequest Request;
	Request.Master    = &Master;
	Request.Analysis  = &Analysis;
	Request.Layout    = &Layout;
	Request.VFType    = VFType;
	Request.PassType  = PassType;
	Request.bBindless = bBindless;
	Request.DebugName = std::string(DebugName);

	MaterialDetail::FEmitResult Emitted;
	if (!MaterialDetail::EmitMaterialShaders(Request, Emitted))
	{
		OutPass.Diagnostic = Emitted.Diagnostic;
		if (OutDiag != nullptr)
		{
			*OutDiag = Emitted.Diagnostic;
		}
		return false;
	}

	OutPass.VertexSource   = Emitted.Vertex.Source;
	OutPass.FragmentSource = Emitted.Fragment.Source;
	OutPass.ComputeSource  = Emitted.Compute.Source;

	if (!bCompile)
	{
		return true;
	}

	IShaderProgramCompiler* const Compiler = GetShaderProgramCompiler();
	if (Compiler == nullptr)
	{
		SetTemplateRefusal(OutDiag, "the ShaderProgramCompiler service is not installed: a material stage "
			"cannot be compiled without it");
		OutPass.Diagnostic = (OutDiag != nullptr) ? *OutDiag : FMaterialCompileDiagnostic{};
		return false;
	}

	const std::string DebugNameText(DebugName);
	const std::vector<EShaderStageType> Stages = MaterialDetail::GetPassStages(PassType);
	for (const EShaderStageType Stage : Stages)
	{
		const std::string& Source = (Stage == EShaderStageType::Vertex) ? OutPass.VertexSource
			: (Stage == EShaderStageType::Fragment) ? OutPass.FragmentSource
			: OutPass.ComputeSource;
		if (Source.empty())
		{
			SetTemplateRefusal(OutDiag, "the emitter produced an EMPTY " + std::string(ToString(Stage))
				+ " stage for " + DebugNameText + ": the pass/vertex-factory combination is not emittable");
			OutPass.Diagnostic = (OutDiag != nullptr) ? *OutDiag : FMaterialCompileDiagnostic{};
			return false;
		}

		FProgramKey Key;
		std::vector<std::uint32_t> Spirv;
		std::string RawDiagnostic;
		if (!Compiler->CompileGlsl(Source, Stage, Platform, DebugNameText + ShaderFileSuffix(Stage), Key,
				Spirv, &RawDiagnostic))
		{
			if (RawDiagnostic.empty())
			{
				RawDiagnostic = "the shader compiler rejected the emitted stage without a diagnostic";
			}
			MaterialDetail::MapCompilerDiagnostics(RawDiagnostic,
				DebugNameText + ShaderFileSuffix(Stage), OutPass.Diagnostic);
			if (OutDiag != nullptr)
			{
				*OutDiag = OutPass.Diagnostic;
			}
			return false;
		}

		if (Stage == EShaderStageType::Vertex)
		{
			OutPass.VertexKey   = Key;
			OutPass.VertexSpirv = std::move(Spirv);
		}
		else if (Stage == EShaderStageType::Fragment)
		{
			OutPass.FragmentKey   = Key;
			OutPass.FragmentSpirv = std::move(Spirv);
		}
		else
		{
			OutPass.ComputeKey   = Key;
			OutPass.ComputeSpirv = std::move(Spirv);
		}
	}
	return true;
}

bool FMaterialCompilerModule::RunCpuMathSelfTest(std::string& OutReport, std::uint32_t& OutFailures)
{
	return MaterialDetail::RunCpuMathSelfTest(OutReport, OutFailures);
}

bool FMaterialCompilerModule::MapCompilerDiagnostic(std::string_view RawCompilerLog,
	std::string_view ShaderName, FMaterialCompileDiagnostic& OutDiag)
{
	MaterialDetail::MapCompilerDiagnostics(RawCompilerLog, ShaderName, OutDiag);
	OutDiag.bSuccess = false;
	// `Line == 0` is the mapper's own "template-level failure" sentinel: nothing the author wrote is wrong
	// (a GLSL version mismatch, a broken emitter, ...), so there is no block-relative line to report.
	return OutDiag.Line != 0u;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// IMaterialCompiler -- the `.mcmat` bake
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FMaterialCompilerModule::CookPlatform(const FMaterialAsset& Master,
	const MaterialDetail::FAnalysisOutput& Analysis, EShaderPlatformType Platform,
	FMaterialCookedPlatformEntry& OutEntry, std::vector<FMaterialCompiledBlob>& OutBlobs,
	FMaterialCompileDiagnostic* OutDiag)
{
	OutEntry = FMaterialCookedPlatformEntry{};
	OutEntry.Platform = Platform;

	// The bindless decision is the PLATFORM's, not a device probe: `Vulkan12` is the HighEnd / descriptor-
	// indexing track, so its modules are compiled and recorded against the Set 1 table. A cook has no
	// device, and a `.mcmat` must be a pure function of its inputs -- a run-time capability probe here
	// would make the file depend on the machine that baked it.
	const bool bBindless = (Platform == EShaderPlatformType::Vulkan12);

	const FMaterialShaderLayout Permutations =
		EnumerateMaterialShaderLayout(Master, Analysis.Analysis);
	for (const FMaterialShaderPermutationKey& Permutation : Permutations.Permutations)
	{
		const std::string DebugName = Master.Name + "_" + ToString(Permutation.VertexFactoryType) + "_"
			+ ToString(Permutation.PassType);

		FMaterialCompiledPass Compiled;
		if (!EmitPass(Master, Analysis.Analysis, Analysis.Layout, Permutation.VertexFactoryType,
				Permutation.PassType, bBindless, Platform, DebugName, /*bCompile=*/true, Compiled, OutDiag))
		{
			if (OutDiag != nullptr)
			{
				OutDiag->Message = "[" + std::string(ToString(Platform)) + "] " + DebugName + ": "
					+ OutDiag->Message;
			}
			return false;
		}

		FMaterialCookedPassProgram Pass;
		Pass.VertexFactoryType = Permutation.VertexFactoryType;
		Pass.PassType          = Permutation.PassType;
		Pass.bBindless         = bBindless;
		Pass.VertexKey         = Compiled.VertexKey;
		Pass.FragmentKey       = Compiled.FragmentKey;
		Pass.ComputeKey        = Compiled.ComputeKey;
		Pass.UniformBindings   = Compiled.Bindings.UniformBindings;
		Pass.SampledBindings   = Compiled.Bindings.SampledBindings;
		Pass.StorageBindings   = Compiled.Bindings.StorageBindings;
		OutEntry.Passes.push_back(Pass);

		const auto AppendBlob = [&OutBlobs, Platform](EShaderStageType Stage, const FProgramKey& Key,
			const std::vector<std::uint32_t>& Words)
		{
			if (!Key.IsValid() || Words.empty() || HasBlob(OutBlobs, Key))
			{
				return;
			}
			FMaterialCompiledBlob Blob;
			Blob.Platform = Platform;
			Blob.Stage    = Stage;
			Blob.Key      = Key;
			Blob.Words    = Words;
			OutBlobs.push_back(std::move(Blob));
		};
		AppendBlob(EShaderStageType::Vertex, Compiled.VertexKey, Compiled.VertexSpirv);
		AppendBlob(EShaderStageType::Fragment, Compiled.FragmentKey, Compiled.FragmentSpirv);
		AppendBlob(EShaderStageType::Compute, Compiled.ComputeKey, Compiled.ComputeSpirv);
	}

	std::sort(OutEntry.Passes.begin(), OutEntry.Passes.end(),
		[](const FMaterialCookedPassProgram& Lhs, const FMaterialCookedPassProgram& Rhs) noexcept
		{
			if (Lhs.PassType != Rhs.PassType)
			{
				return static_cast<std::uint32_t>(Lhs.PassType) < static_cast<std::uint32_t>(Rhs.PassType);
			}
			return static_cast<std::uint32_t>(Lhs.VertexFactoryType)
				< static_cast<std::uint32_t>(Rhs.VertexFactoryType);
		});
	return true;
}

bool FMaterialCompilerModule::CookMaterialToRecord(const FMaterialAsset& Master,
	std::span<const FMaterialLayerAsset* const> Layers,
	std::span<const EShaderPlatformType> Platforms, FMaterialCooked& OutCooked,
	std::vector<FMaterialCompiledBlob>& OutCompiledBlobs, FMaterialCompileDiagnostic* OutDiag)
{
	OutCooked = FMaterialCooked{};
	OutCompiledBlobs.clear();
	if (OutDiag != nullptr)
	{
		*OutDiag = FMaterialCompileDiagnostic{};
	}
	if (Platforms.empty())
	{
		SetTemplateRefusal(OutDiag, "a material cook needs at least ONE platform: an empty platform set "
			"would produce a `.mcmat` no process can load");
		return false;
	}

	const std::vector<const FMaterialLayerAsset*> Resolved(Layers.begin(), Layers.end());
	MaterialDetail::FAnalysisOutput Analysis;
	if (!MaterialDetail::AnalyzeMaterialAsset(Master, Resolved, Analysis))
	{
		if (OutDiag != nullptr)
		{
			*OutDiag = Analysis.Diagnostic;
		}
		return false;
	}

	OutCooked.Name         = Master.Name;
	OutCooked.AssetGuid    = Master.Guid;
	OutCooked.ContentHash  = MaterialDetail::ComputeMaterialIrHash(Master, Analysis.Analysis, Analysis.Layout);
	OutCooked.Domain       = Master.Domain;
	OutCooked.BlendMode    = Master.BlendMode;
	OutCooked.ShadingModel = Master.ShadingModel;
	OutCooked.UsageFlags   = Master.UsageFlags;
	OutCooked.bTwoSided    = Master.bTwoSided;
	OutCooked.bCastShadow  = Master.bCastShadow;
	OutCooked.bReceiveShadow = Master.bReceiveShadow;
	OutCooked.AlphaClipValue = Master.AlphaClipValue;
	OutCooked.Outline        = Master.Outline;
	OutCooked.Analysis       = Analysis.Analysis;
	OutCooked.Layout         = Analysis.Layout;

	// The authored defaults, one per frozen slot, resolved by the SAME name the layout assigned.
	OutCooked.Defaults.assign(OutCooked.Layout.Slots.size(), FMaterialParamDefault{});
	for (std::size_t Index = 0; Index < OutCooked.Layout.Slots.size(); ++Index)
	{
		const FMaterialParamSlot& Slot = OutCooked.Layout.Slots[Index];
		if (!FindAuthoredDefault(Master, Resolved, Slot.Name, OutCooked.Defaults[Index]))
		{
			// A slot with no descriptor can only be a `StaticSwitch` carried for the key, or a layering
			// artefact; it keeps the zero default and is reported, because a silent zero is a value the
			// author did not write.
			MAHO_LOG_WARN("MaterialCompiler",
				"material '{}': parameter slot '{}' has no authored descriptor; its default is zero",
				Master.Name, Slot.Name);
		}
	}

	for (const EShaderPlatformType Platform : Platforms)
	{
		for (const FMaterialCookedPlatformEntry& Existing : OutCooked.Platforms)
		{
			if (Existing.Platform == Platform)
			{
				// A duplicated platform would make the record's platform table ambiguous (and the reader
				// refuses it), so the cook refuses it FIRST with a message naming the platform.
				SetTemplateRefusal(OutDiag, std::string("the platform ") + ToString(Platform)
					+ " was requested twice in one cook");
				return false;
			}
		}
		FMaterialCookedPlatformEntry Entry;
		if (!CookPlatform(Master, Analysis, Platform, Entry, OutCompiledBlobs, OutDiag))
		{
			return false;
		}
		OutCooked.Platforms.push_back(std::move(Entry));
	}

	std::sort(OutCooked.Platforms.begin(), OutCooked.Platforms.end(),
		[](const FMaterialCookedPlatformEntry& Lhs, const FMaterialCookedPlatformEntry& Rhs) noexcept
		{
			return static_cast<std::uint8_t>(Lhs.Platform) < static_cast<std::uint8_t>(Rhs.Platform);
		});
	if (OutDiag != nullptr)
	{
		OutDiag->bSuccess = true;
	}
	return true;
}

bool FMaterialCompilerModule::CookMaterialToBytes(const FMaterialAsset& Master,
	std::span<const FMaterialLayerAsset* const> Layers,
	std::span<const EShaderPlatformType> Platforms, std::vector<std::byte>& OutMcmatBytes,
	std::vector<FMaterialCompiledBlob>& OutCompiledBlobs, FMaterialCompileDiagnostic* OutDiag)
{
	OutMcmatBytes.clear();

	FMaterialCooked Cooked;
	if (!CookMaterialToRecord(Master, Layers, Platforms, Cooked, OutCompiledBlobs, OutDiag))
	{
		return false;
	}

	EMaterialCookedErrorType EncodeError = EMaterialCookedErrorType::None;
	if (!SerializeMaterialCooked(Cooked, OutMcmatBytes, &EncodeError))
	{
		SetTemplateRefusal(OutDiag, std::string("the cooked record failed to serialize: ")
			+ ToString(EncodeError));
		return false;
	}
	if (OutDiag != nullptr)
	{
		OutDiag->bSuccess = true;
	}
	return true;
}

} // namespace Maho::MaterialCompiler

// `Material` (the runtime registry) and `ShaderProgram` (the library whose ShaderDDC every stage goes
// through) must be installed first; `ShaderProgramCompiler` (the `shaderc` owner) too. A `TYPE Compiler`
// module may depend on Runtime modules -- that is the legal direction of the F3-F7 inversion -- and it
// names no `.lib`: every one of these is resolved through the service registry at run time.
static constexpr const char* KMaterialCompilerDependencies[] = { "Material", "ShaderProgram",
	"ShaderProgramCompiler", "Log", nullptr };

MAHO_IMPLEMENT_MODULE(Maho::MaterialCompiler::FMaterialCompilerModule, "MaterialCompiler",
	KMaterialCompilerDependencies)