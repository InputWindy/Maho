/// @file
/// @brief Anonymous `Material.dll`: the Runtime material REGISTRY (cooked `.mcmat` + dev-path source
///        `.mmat`), the instance/parameter table, the unified `MaterialParamSSBO` ring, the PSO cache and
///        the checkerboard fallback pipeline -- behind ONE `IMaterialService`.
///
/// Installation shape:
///   - **Always**: the reflect registrations (when `Reflect` is installed), the archive round trips (when
///     `Archive` is), the `.mcmat` decoder + validator, the frozen layout of every registered material, the
///     parameter ring and the PSO cache. A cook process, a CLI or a Sandbox gets the whole CPU half with
///     no device at all.
///   - **When `RHI` is present**: the `MaterialParamSSBO` ring, the four reserved 1x1 default textures and
///     the PSO caches (`IRHI::CreateGraphicsPipeline` / `CreateComputePipeline`).
///   - **When a fallback compiler is reverse-registered** (the `IMaterialFallbackCompiler` ABI declared by
///     `Public/Material/IMaterial.h`): source `.mmat` analysis, GLSL emission and per-permutation
///     compilation. NOTHING in this tree registers one -- analysing authored source is a cook-side pass and
///     this engine ships no such module -- so in practice `HasFallbackCompiler()` is always `false` here and
///     a source `.mmat` is refused with a diagnostic that names the supported alternative. The hook stays
///     because it is the read-only ABI of the public header, not because a provider exists.
///
/// Every material a shipped process runs is therefore a cooked record, whose every `FProgramKey` is
/// validated against the loaded `ShaderLibrary.bin` at LOAD time, and whose two fallback stages are ordinary
/// precompiled programs acquired by ID (`"Material.Fallback.Vertex"` / `"Material.Fallback.Fragment"`).
///
/// ## `MAHO_SPIRV_ONLY` -- the shipped shape has no source path at all
///
/// `MAHO_SPIRV_ONLY` is `1` for the `Shipping` configuration only (`cmake/MahoBuildConfig.cmake`), and in
/// that configuration the source half does not merely go unused -- it is COMPILED OUT:
///
///   * `RegisterFallbackCompiler` refuses (and logs) every registration, so `HasFallbackCompiler()` stays
///     `false` even if some out-of-tree provider were copied next to a ship build;
///   * `RegisterMaterial` / `UpdateMaterial` (the source `.mmat` entry points) are cut down to a refusal
///     whose diagnostic is `"MAHO_SPIRV_ONLY build accepts only cooked .mcmat materials"`; no analyser,
///     emitter or per-permutation compile is reachable from this translation unit;
///   * `RegisterCookedMaterial` / `RegisterCookedMaterialBytes` are untouched -- they are the ship path,
///     and they already validate every pass key against the loaded `IShaderProgramLibrary` before a
///     pipeline is created.
///
/// A `Debug` / `Release` build keeps the whole source path for a provider that registers itself; with no
/// provider installed it answers the same refusal, at run time instead of at compile time.
///
/// What is NOT here (and must never come back): the GLSL emitter, the static analyzer, the template engine
/// and the CPU-math oracle. They are cook-side passes, which is why this translation unit includes no
/// `<Render/...>` header, emits no `#version` text and can be loaded in a process that has no compiler on
/// disk.
///
/// Independence: nothing here includes, links or names an EXCLUDED plugin (the authoritative list is
/// `docs/MAHO_ENGINEERING_RED_LINES.md`), and no producer of any other capability is reached directly.
/// `dumpbin /DEPENDENTS Material.dll` is `MahoCore.dll + CRT + KERNEL32.dll`, and every neighbour is reached
/// through the service registry.
#include <Material/IMaterial.h>
#include <Material/MaterialCookedFormat.h>
#include <Material/MaterialIR.h>
#include <Material/MaterialParamLayout.h>
#include <Material/MaterialShaderABI.h>
#include <Material/MaterialTypes.h>

#include <Archive/IArchive.h>
#include <Asset/IAsset.h>
// `MAHO_CHECKF`: the contract assertion the block-marker splicer reports through. Core is header +
// `MahoCore.dll`, which this plugin already links, so this adds no dependency.
#include <Core/Base/Fatal.h>
#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Reflect/IReflect.h>
#include <RHI/IRHI.h>
// The ONE shader-program funnel. `Material` owns no compiler AND no cache of its own: the two fallback
// stages are ACQUIRED BY PROGRAM ID from the loaded `ShaderLibrary.bin` (`AcquireProgramForDevice`), and a
// source `.mmat` -- if a provider ever reverse-registers the `IMaterialFallbackCompiler` ABI -- hands its
// GLSL to that provider, never to this module. Header-only (`ShaderProgram.Interfaces` is an include path),
// so `dumpbin /DEPENDENTS Material.dll` gains nothing.
#include <Shader/IShaderProgramLibrary.h>
#include <Shader/ShaderPlatform.h>
#include <VFS/IVFS.h>

#include "MaterialCodec.h"
#include "MaterialParamBuffer.h"
#include "MaterialShaderMap.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho::Material
{

namespace
{

/// @brief Hard ceiling on registered Master Materials (the GPU table is the real limit, this bounds the CPU
///        side so a runaway script cannot exhaust memory).
constexpr std::uint32_t KMaxMaterials = 4096u;

/// @brief Hard ceiling on registered layers.
constexpr std::uint32_t KMaxLayers = 4096u;

/// @brief Hard ceiling on live material instances.
///
/// R7A removed the separate `16384` here: a material instance that owns no `MaterialParamSSBO` header slot
/// is not addressable by any shader, so the SSBO's own ABI ceiling (`KMaterialSsboMaxInstances`) IS the
/// instance ceiling. A second, larger number could only ever admit a record that no shader can read.
constexpr std::uint32_t KMaxInstances = KMaterialSsboMaxInstances;

/// @brief Hard ceiling on the 14-bit shading-bin space the VisBuffer tile binning routes on.
constexpr std::uint32_t KMaxShadingBins = 16384u;

/// @brief The EXTRA colour attachments `Target` asks for, as the span `IRHI` consumes (Gap #1 / 1.3).
///
/// `ColorAttachmentCount` is the TOTAL attachment count (attachment 0 is `ColorFormat`), so the extras are
/// `ColorAttachmentCount - 1`. Both the declared count and the fixed array are clamped to three, which is what
/// makes a malformed target a SINGLE-target pipeline instead of a span that reads past the array.
///
/// The returned span aliases `Target.ExtraColorFormats`, i.e. the CALLER's object: every use of it is inside
/// the pipeline-creation call that owns that object, so no lifetime is extended past it.
[[nodiscard]] std::span<const ERHIFormat> ExtraAttachmentSpan(
	const FMaterialPipelineTargetDesc& Target) noexcept
{
	const std::uint32_t Declared = (Target.ColorAttachmentCount > 1u) ? (Target.ColorAttachmentCount - 1u) : 0u;
	const std::uint32_t Clamped  = (Declared < 3u) ? Declared : 3u;
	return std::span<const ERHIFormat>(Target.ExtraColorFormats, Clamped);
}

/// @brief Folds the pipeline target / render state into one 64-bit PSO sub-key.
[[nodiscard]] std::uint64_t MakePipelineSubKey(const FMaterialPipelineTargetDesc& Target,
	std::uint32_t RenderStateHash) noexcept
{
	FMaterialHasher Hasher;
	Hasher.AppendText("MahoMaterialPSO");
	Hasher.AppendU32(static_cast<std::uint32_t>(Target.ColorFormat));
	Hasher.AppendU32(static_cast<std::uint32_t>(Target.DepthFormat));
	Hasher.AppendBool(Target.bDepthTest);
	Hasher.AppendBool(Target.bDepthWrite);
	Hasher.AppendU32(static_cast<std::uint32_t>(Target.CullMode));
	Hasher.AppendU32(static_cast<std::uint32_t>(Target.FrontFace));
	Hasher.AppendU32(static_cast<std::uint32_t>(Target.BlendMode));
	Hasher.AppendU32(Target.PushConstantBytes);
	// Gap #1 / 1.3: the MULTI-TARGET tail is part of the PSO identity. A one-target and a four-target pass
	// differ in `VkPipelineRenderingCreateInfo` and in the blend-state array, so a shared sub-key would hand
	// the surface-cache capture the single-target pipeline cached under the same material.
	Hasher.AppendU32(Target.ColorAttachmentCount);
	for (const ERHIFormat ExtraFormat : Target.ExtraColorFormats)
	{
		Hasher.AppendU32(static_cast<std::uint32_t>(ExtraFormat));
	}
	Hasher.AppendU32(RenderStateHash);
	const FMaterialHash128 Hash = Hasher.Finalize128();
	return Hash.High ^ (Hash.Low * 0x9E3779B97F4A7C15ull);
}

/// @brief One registered Master Material: the asset, its frozen analysis and its permutation jobs.
struct FMaterialRecord
{
	bool                         bLive = false;
	std::uint32_t                Generation = 0;
	FMaterialAsset               Asset;
	FMaterialStaticAnalysisResult Analysis{};
	FMaterialParamLayout         Layout{};
	FMaterialHash128             ContentHash{};
	std::vector<FMaterialLayerAsset> ResolvedLayers;
	std::vector<std::size_t>     JobIndices;

	/// @brief `true` for a `.mcmat` record: its permutations come from the cook, never from a compiler.
	///
	/// A cooked record must be handled differently in exactly three places, and the flag is the ONE switch
	/// they read: `RegisterPermutations` (fill jobs READY from the record instead of enqueueing them),
	/// `PumpAsyncCompilations` (never compile one) and `MakeShaderKeyFor` (drop the feature level from the
	/// identity, so a cook and a run on another device tier land in the SAME job slot).
	bool                         bCooked = false;

	/// @brief The cooked permutations of the CURRENT platform, ascending `(PassType, VertexFactoryType)`.
	///
	/// Empty for a source-registered material. `FindCookedPass` is the only reader.
	std::vector<FMaterialCookedPassProgram> CookedPasses;

	/// @brief The cooked pass that serves `(VFType, PassType)`, or `nullptr` (a permutation the cook did
	///        NOT bake -- the caller must fall back rather than build a pipeline with a wrong module).
	[[nodiscard]] const FMaterialCookedPassProgram* FindCookedPass(EVertexFactoryType VFType,
		EMaterialPassType PassType) const noexcept
	{
		for (const FMaterialCookedPassProgram& Pass : CookedPasses)
		{
			if (Pass.VertexFactoryType == VFType && Pass.PassType == PassType)
			{
				return &Pass;
			}
		}
		return nullptr;
	}
};

/// @brief One registered layer.
struct FLayerRecord
{
	bool                bLive = false;
	std::uint32_t       Generation = 0;
	FMaterialLayerAsset Asset;
};

/// @brief One live Material Instance: its values and its slot in the unified parameter buffer.
struct FInstanceRecord
{
	bool                    bLive = false;
	std::uint32_t           Generation = 0;
	FMaterialInstanceAsset  Asset;
	FMaterialHandle         Parent{};
	FMaterialParamLayout    Layout{};
	std::int32_t            GpuIndex = -1;
	std::uint32_t           ShadingBinId = 0;
	std::uint32_t           BoolBits = 0;
	std::uint32_t           MaterialFlags = 0;
	std::vector<FVec4>      ParamValues;      ///< `Layout.ParamVec4Count` rows of resolved values
	std::vector<FMaterialTextureRef> TextureValues;
	std::vector<FVec4>      CustomData;       ///< always four rows
	std::size_t             LastFlushFrame = 0;
};

// ── The two fallback stages are PROGRAM IDS ──────────────────────────────────────────────────────
//
// The checkerboard proxy that still draws while a material is compiling used to be two embedded `.glsl`
// files in THIS module, assembled from `constexpr FShaderProgramDesc`s and handed to the shader cache as
// TEXT. Both are gone: the stages are pure GLSL under `Private/Shaders/`, are compiled OFFLINE into
// `ShaderLibrary.bin` by `cmake/MahoOfflineShaderPack.py` under exactly these two ids, and this Runtime
// module ACQUIRES their SPIR-V BY ID:
//
//     ShaderLib->AcquireProgramForDevice(FProgramId::FromLiteral("Material.Fallback.Vertex"),
//                                        EShaderStageType::Vertex, {}, FallbackVertexSpirv, &Key, &Diag)
//
// which is the same call every other built-in program makes. The consequence is the point of the split:
// this module contains no `#version` text, needs no compiler, and a MISS is a diagnostic that names the id
// (which is what a stale or absent `ShaderLibrary.bin` produces) instead of a silently wrong pipeline.

/// @brief The two fallback program ids (the catalog's own literals, spelled once).
inline constexpr const char* KFallbackVertexProgramId   = "Material.Fallback.Vertex";
inline constexpr const char* KFallbackFragmentProgramId = "Material.Fallback.Fragment";

} // namespace

/// @brief The anonymous `Material` module: `IModule` lifecycle plus the whole service.
class FMaterialModule final
	: public Maho::IModule
	, public Maho::IMaterialService
{
public:
	FMaterialModule();
	~FMaterialModule() override;

	FMaterialModule(const FMaterialModule&)            = delete;
	FMaterialModule& operator=(const FMaterialModule&) = delete;

	// ── IModule ───────────────────────────────────────────────────────────────────────────
	bool Startup(FModuleContext& Context) override;
	void Shutdown(FModuleContext& Context) override;

	// ── IMaterialService: lifetime ────────────────────────────────────────────────────────
	bool Initialize(const FMaterialServiceConfig& Config) override;
	void Shutdown() override;
	[[nodiscard]] bool IsGpuReady() const noexcept override;

	// ── Assets ────────────────────────────────────────────────────────────────────────────
	FMaterialLayerHandle RegisterLayer(const FMaterialLayerAsset& Layer) override;
	bool UpdateLayer(FMaterialLayerHandle Handle, const FMaterialLayerAsset& Layer) override;
	bool UnregisterLayer(FMaterialLayerHandle Handle) override;

	FMaterialHandle RegisterMaterial(const FMaterialAsset& Master,
		FMaterialCompileDiagnostic* OutDiag) override;
	bool UpdateMaterial(FMaterialHandle Handle, const FMaterialAsset& Master,
		FMaterialCompileDiagnostic* OutDiag) override;
	bool UnregisterMaterial(FMaterialHandle Handle) override;
	[[nodiscard]] bool GetMaterial(FMaterialHandle Handle, FMaterialAsset& OutMaster) const override;

	// ── Instances ─────────────────────────────────────────────────────────────────────────
	FMaterialInstanceHandle CreateInstance(const FMaterialInstanceAsset& InstanceDesc) override;
	bool UpdateInstance(FMaterialInstanceHandle Handle,
		const FMaterialInstanceAsset& InstanceDesc) override;
	bool SetInstanceScalar(FMaterialInstanceHandle Handle, std::string_view Name, float Value) override;
	bool SetInstanceVector(FMaterialInstanceHandle Handle, std::string_view Name,
		const FVec4& Value) override;
	bool SetInstanceInt(FMaterialInstanceHandle Handle, std::string_view Name,
		std::int32_t Value) override;
	bool SetInstanceBool(FMaterialInstanceHandle Handle, std::string_view Name, bool Value) override;
	bool SetInstanceTexture(FMaterialInstanceHandle Handle, std::string_view Name,
		FMaterialTextureRef Ref) override;
	bool SetInstanceCustomData(FMaterialInstanceHandle Handle, const FVec4& CustomData0,
		const FVec4& CustomData1, const FVec4& CustomData2, const FVec4& CustomData3) override;
	bool DestroyInstance(FMaterialInstanceHandle Handle) override;
	[[nodiscard]] bool GetInstanceParent(FMaterialInstanceHandle Handle,
		FMaterialHandle& OutParent) const override;

	// ── Analysis ──────────────────────────────────────────────────────────────────────────
	bool AnalyzeMaterial(const FMaterialAsset& Master, FMaterialStaticAnalysisResult& OutAnalysis,
		FMaterialParamLayout& OutLayout, FMaterialCompileDiagnostic& OutDiag) const override;
	bool CompileCheck(const FMaterialAsset& Master, EVertexFactoryType VFType,
		EMaterialPassType PassType, FMaterialCompileDiagnostic& OutDiag,
		std::string* OutGeneratedGlsl) const override;
	[[nodiscard]] bool MapCompilerDiagnostic(std::string_view RawCompilerLog,
		std::string_view ShaderName, FMaterialCompileDiagnostic& OutDiag) const override;
	[[nodiscard]] bool GetMaterialParamLayout(FMaterialHandle Handle,
		FMaterialParamLayout& OutLayout) const override;
	[[nodiscard]] bool GetMaterialAnalysis(FMaterialHandle Handle,
		FMaterialStaticAnalysisResult& OutAnalysis) const override;
	[[nodiscard]] FMaterialHash128 ComputeMaterialContentHash(
		const FMaterialAsset& Master) const override;
	[[nodiscard]] FMaterialShaderLayout ComputeShaderLayout(
		const FMaterialAsset& Master) const override;

	// ── Runtime ───────────────────────────────────────────────────────────────────────────
	void PumpAsyncCompilations(std::size_t FrameSlot) override;
	void FlushDirtyParameters(std::size_t FrameSlot) override;
	[[nodiscard]] FRHIPipelineHandle GetOrFallbackGraphicsPipeline(FMaterialInstanceHandle Instance,
		EVertexFactoryType VFType, EMaterialPassType PassType,
		const FMaterialPipelineTargetDesc& TargetDesc) override;
	[[nodiscard]] FRHIComputePipelineHandle GetOrFallbackShadingComputePipeline(
		FMaterialInstanceHandle Instance, EVertexFactoryType VFType) override;
	[[nodiscard]] FRHIBufferHandle GetMaterialParamSSBO(std::size_t FrameSlot) const noexcept override;
	[[nodiscard]] FMaterialGlobalConstants GetGlobalConstants() const noexcept override;
	[[nodiscard]] std::uint32_t GetShadingBinId(FMaterialInstanceHandle Instance) const noexcept override;
	[[nodiscard]] std::uint32_t GetInstanceIndex(FMaterialInstanceHandle Instance) const noexcept override;
	void GetSet0BindingCounts(FMaterialInstanceHandle Instance, EVertexFactoryType VFType,
		EMaterialPassType PassType, std::uint32_t& OutUniformBindings,
		std::uint32_t& OutSampledBindings, std::uint32_t& OutStorageBindings) const override;
	[[nodiscard]] FMaterialServiceStats GetStats() const noexcept override;

	// ── Default textures ─────────────────────────────────────────────────────────────────
	[[nodiscard]] FRHITextureHandle GetDefaultWhiteTexture() const noexcept override;
	[[nodiscard]] FRHITextureHandle GetDefaultBlackTexture() const noexcept override;
	[[nodiscard]] FRHITextureHandle GetDefaultNormalTexture() const noexcept override;
	[[nodiscard]] FRHITextureHandle GetDefaultOrmTexture() const noexcept override;
	[[nodiscard]] FMaterialTextureRef GetDefaultTextureRef(
		EMaterialTextureSourceType SourceType) const noexcept override;

	// ── Codecs / DDC ─────────────────────────────────────────────────────────────────────
	bool SerializeMaterialAsset(const FMaterialAsset& Asset, EMaterialCodecFormat Format,
		std::vector<std::byte>& OutBytes) const override;
	bool DeserializeMaterialAsset(FMaterialAsset& OutAsset, EMaterialCodecFormat Format,
		std::span<const std::byte> Bytes) const override;
	bool SerializeLayerAsset(const FMaterialLayerAsset& Asset, EMaterialCodecFormat Format,
		std::vector<std::byte>& OutBytes) const override;
	bool DeserializeLayerAsset(FMaterialLayerAsset& OutAsset, EMaterialCodecFormat Format,
		std::span<const std::byte> Bytes) const override;
	bool SerializeInstanceAsset(const FMaterialInstanceAsset& Asset, EMaterialCodecFormat Format,
		std::vector<std::byte>& OutBytes) const override;
	bool DeserializeInstanceAsset(FMaterialInstanceAsset& OutAsset, EMaterialCodecFormat Format,
		std::span<const std::byte> Bytes) const override;
	[[nodiscard]] std::uint64_t GetDdcHitCount() const noexcept override;
	[[nodiscard]] std::uint64_t GetDdcMissCount() const noexcept override;
	std::size_t ClearDdcMemoryCache() override;

	// ── Self test ────────────────────────────────────────────────────────────────────────
	bool RunCpuMathReferenceSelfTest(std::string& OutReport, std::uint32_t& OutFailures) const override;

	// ── Cooked assets + the reverse-registered compiler (M3 / F6.3) ───────────────────────
	FMaterialHandle RegisterCookedMaterial(const FMaterialCooked& Cooked,
		FMaterialCompileDiagnostic* OutDiag) override;
	FMaterialHandle RegisterCookedMaterialBytes(std::span<const std::byte> McmatBytes,
		FMaterialCompileDiagnostic* OutDiag) override;
	[[nodiscard]] bool GetMaterialContentHash(FMaterialHandle Handle,
		FMaterialHash128& OutContentHash) const override;
	[[nodiscard]] bool HasFallbackCompiler() const noexcept override;
	bool RegisterFallbackCompiler(IMaterialFallbackCompiler* Compiler) override;
	bool UnregisterFallbackCompiler(IMaterialFallbackCompiler* Compiler) override;

private:
	// ── Lookup ────────────────────────────────────────────────────────────────────────────
	[[nodiscard]] FMaterialRecord* FindMaterial(FMaterialHandle Handle) noexcept;
	[[nodiscard]] const FMaterialRecord* FindMaterial(FMaterialHandle Handle) const noexcept;
	[[nodiscard]] FInstanceRecord* FindInstance(FMaterialInstanceHandle Handle) noexcept;
	[[nodiscard]] const FInstanceRecord* FindInstance(FMaterialInstanceHandle Handle) const noexcept;
	[[nodiscard]] const FMaterialRecord* FindMaterialByHash(const FMaterialHash128& Hash) const noexcept;

	// ── Registration helpers ──────────────────────────────────────────────────────────────
	[[nodiscard]] std::vector<const FMaterialLayerAsset*> ResolveLayers(const FMaterialAsset& Master) const;
	[[nodiscard]] FMaterialShaderKey MakeShaderKey(const FMaterialRecord& Record,
		EVertexFactoryType VFType, EMaterialPassType PassType, bool bBindless) const;
	/// @brief `MakeShaderKey`, with the COOKED identity rule applied (see `FMaterialRecord::bCooked`).
	[[nodiscard]] FMaterialShaderKey MakeShaderKeyFor(const FMaterialRecord& Record,
		EVertexFactoryType VFType, EMaterialPassType PassType, bool bBindless) const;
	void RegisterPermutations(FMaterialRecord& Record);
	/// @brief Inserts `Record` into the table (reusing a dead slot) and returns its handle.
	FMaterialHandle InsertRecord(FMaterialRecord&& Record);
	/// @brief Fills one permutation job with the COOKED bytecode so `GetOrFallback*Pipeline` can build it.
	/// @return The job index (registered, then marked `Ready`).
	std::size_t FillCookedJob(FMaterialRecord& Record, const FMaterialCookedPassProgram& Pass,
		const std::vector<std::uint32_t>& Vertex, const std::vector<std::uint32_t>& Fragment,
		const std::vector<std::uint32_t>& Compute);
	void ResolveInstanceValues(FInstanceRecord& Instance, const FMaterialRecord& Material) const;
	void UploadInstance(FInstanceRecord& Instance, const FMaterialRecord& Material);
	[[nodiscard]] bool SetNumeric(FMaterialInstanceHandle Handle, std::string_view Name,
		const float* Components, std::uint32_t ComponentCount);

	// ── GPU ──────────────────────────────────────────────────────────────────────────────
	/// @brief Compiles ONE permutation's stages by delegating to the reverse-registered compiler.
	[[nodiscard]] bool CompileOneJob(MaterialDetail::FMaterialShaderJob& Job);
	/// @brief Points the unified `ShaderDDC`'s disk layer at `Config.DdcVirtualDirectory`.
	///
	/// The disk layer belongs to the fallback compiler ABI, which some out-of-tree provider would install at
	/// ITS `Startup()`. A `Material` that initializes BEFORE such a provider cannot retarget it yet
	/// (`SetFallbackCacheDirectory` is then a documented no-op), so this is retried from the first compile
	/// -- which is, after all, the first moment the directory can matter -- instead of being a one-shot
	/// call whose success depends on the install order.
	void ApplyShaderCacheDirectory(IShaderProgramLibrary& ShaderLib);
	[[nodiscard]] FRHIPipelineHandle GetFallbackPipeline(const FMaterialPipelineTargetDesc& Target);
	[[nodiscard]] bool EnsureFallbackShaders();
	[[nodiscard]] std::uint32_t GetFeatureLevelValue() const noexcept;
	/// @brief Registers the IR types on FIRST USE, so the plugin works whichever order `Reflect` installs in.
	void EnsureReflection() const;
	/// @brief Publishes the three IR types into the runtime asset hub (`.masset` container support).
	void RegisterAssetTypes();
	/// @brief Withdraws those codecs BEFORE this module unloads (their closure lives in this DLL).
	void UnregisterAssetTypes();

	// ── State ────────────────────────────────────────────────────────────────────────────
	IRHI*            Rhi    = nullptr;
	IVirtualFileSystem* Vfs = nullptr;
	/// @brief The reverse-registered fallback compiler, or `nullptr` (nothing in this tree registers one).
	///
	/// A RAW pointer owned by the OTHER module: it is non-null only between that module's `Startup` and
	/// `Shutdown`, which is exactly the window `Register` / `Unregister` bracket. Every use is null-checked
	/// at the call site -- there is no "assume the compiler is there" path anywhere in this file.
	IMaterialFallbackCompiler* FallbackCompiler = nullptr;

	FMaterialServiceConfig                  Config{};
	bool                                    bInitialized = false;
	bool                                    bGpuReady    = false;
	mutable bool                            bReflectionRegistered = false;
	bool                                    bAssetTypesRegistered = false;
	/// @brief Serializes the `.masset` decode closures: the Archive hub they call need not be re-entrant.
	mutable std::mutex                      AssetDecodeLock;
	/// @brief The parameter-ring depth resolved in `Initialize`: the DEVICE's K
	///        (`IRHI::GetFramesInFlight()`).
	///
	/// `0` means "no ring yet" (before `Initialize`), which is what makes the pre-initialize slot lookups
	/// below refuse instead of indexing ring position 0. It is never a configurable copy of K.
	std::size_t                             FramesInFlight = 0;

	std::vector<FMaterialRecord>            Materials;
	std::vector<FLayerRecord>               Layers;
	std::vector<FInstanceRecord>            Instances;
	std::uint32_t                           NextMaterialIndex = 0;
	std::uint32_t                           NextLayerIndex    = 0;
	std::uint32_t                           NextInstanceIndex = 0;

	MaterialDetail::FMaterialParamBuffer    ParamBuffer;
	MaterialDetail::FMaterialShaderMapRegistry ShaderMaps;
	/// @brief `Config.DdcVirtualDirectory` has actually been handed to the unified `ShaderDDC` (see
	///        `ApplyShaderCacheDirectory`: the call is a no-op until the compiler plugin is installed, so
	///        "configured" and "applied" are two different states).
	bool                                    bDdcDirectoryApplied = false;

	std::vector<std::uint32_t>              FallbackVertexSpirv;
	std::vector<std::uint32_t>              FallbackFragmentSpirv;
	bool                                    bFallbackShadersReady = false;

	/// @brief The four reserved defaults, packed with their REAL bindless slots (see `Initialize`).
	FMaterialTextureRef                     DefaultRefs[4] = {};

	std::uint32_t                           NextShadingBinId = 1;
	std::uint64_t                           FlushCount = 0;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════════

FMaterialModule::FMaterialModule() = default;
FMaterialModule::~FMaterialModule() = default;

bool FMaterialModule::Startup(FModuleContext& Context)
{
	// Register the IR types right away WHEN `Reflect` is already installed; otherwise the first codec call
	// retries (`EnsureReflection`), so the plugin is order-independent inside a scrambled install batch.
	IReflectRegistry* const Reflect = GetReflectRegistry();
	const std::size_t Registered = MaterialDetail::RegisterMaterialReflection(Reflect);
	bReflectionRegistered = (Reflect != nullptr);
	// `Registered` only feeds the install log; in a Shipping build `MAHO_LOG_INFO` compiles its arguments
	// away, so the count is explicitly consumed to stay warning-free under `/W4`.
	(void)Registered;

	if (!Context.Services.Register<IMaterialService>(static_cast<IMaterialService*>(this)))
	{
		MAHO_LOG_ERROR("Material", "the IMaterialService slot was already taken");
		MaterialDetail::UnregisterMaterialReflection(Reflect);
		bReflectionRegistered = false;
		return false;
	}

	MAHO_LOG_INFO("Material",
		"installed: Runtime material registry (cooked `.mcmat` decoder + frozen layout + parameter SSBO + PSO "
		"cache); reflect types={}", Registered);
	return true;
}

void FMaterialModule::EnsureReflection() const
{
	if (bReflectionRegistered)
	{
		return;
	}
	IReflectRegistry* const Reflect = GetReflectRegistry();
	if (Reflect == nullptr)
	{
		return;
	}
	(void)MaterialDetail::RegisterMaterialReflection(Reflect);
	bReflectionRegistered = true;
}

namespace
{

/// @brief The `.masset` `TypeName` of the master material (what a container header carries).
inline constexpr const char* KMaterialMasterAssetTypeName = "FMaterialMasterAsset";
/// @brief The `.masset` `TypeName` of a micro-surface layer asset.
inline constexpr const char* KMaterialLayerAssetTypeName = "FMaterialLayerAsset";
/// @brief The `.masset` `TypeName` of a material instance asset.
inline constexpr const char* KMaterialInstanceAssetTypeName = "FMaterialInstanceAsset";

/// @brief Cuts a `.masset` image down to its payload; a BARE payload is passed through untouched.
///
/// The hub may hand a codec either the whole container (the `ExportMassetAsync` shape) or the raw payload
/// (`RegisterAssetRaw`), and the same decoder must accept both.
[[nodiscard]] std::span<const std::byte> UnwrapMassetPayloadForCodec(std::span<const std::byte> Bytes)
{
	FMassetHeader              Header;
	std::span<const std::byte> Payload;
	if (UnpackMassetPayload(Bytes, Header, Payload))
	{
		return Payload;
	}
	return Bytes;
}

} // namespace

void FMaterialModule::RegisterAssetTypes()
{
	if (bAssetTypesRegistered)
	{
		return;
	}
	IAssetService* const Asset = GetAssetService();
	if (Asset == nullptr)
	{
		// No hub: `.mmat` / `.mmatlayer` / `.mmatinst` still round-trip through `IMaterialService`, they just
		// cannot be wrapped in a `.masset` container. Graceful, never a failure.
		return;
	}

	std::size_t Registered = 0;
	{
		IAssetService::FAssetDecodeFn Decode = [this](std::span<const std::byte> Bytes) -> std::shared_ptr<const void>
		{
			auto Object = std::make_shared<FMaterialAsset>();
			std::lock_guard<std::mutex> Guard(AssetDecodeLock);
			EnsureReflection();
			if (!MaterialDetail::DeserializeMaterial(GetArchiveService(), *Object,
					EMaterialCodecFormat::Binary, UnwrapMassetPayloadForCodec(Bytes)))
			{
				return nullptr;
			}
			return std::shared_ptr<const void>(std::move(Object));
		};
		Registered += Asset->RegisterAssetTypeRaw(KMaterialMasterAssetTypeName,
			MakeAssetTypeDesc<FMaterialAsset>(), std::move(Decode)) ? 1u : 0u;
	}
	{
		IAssetService::FAssetDecodeFn Decode = [this](std::span<const std::byte> Bytes) -> std::shared_ptr<const void>
		{
			auto Object = std::make_shared<FMaterialLayerAsset>();
			std::lock_guard<std::mutex> Guard(AssetDecodeLock);
			EnsureReflection();
			if (!MaterialDetail::DeserializeLayer(GetArchiveService(), *Object,
					EMaterialCodecFormat::Binary, UnwrapMassetPayloadForCodec(Bytes)))
			{
				return nullptr;
			}
			return std::shared_ptr<const void>(std::move(Object));
		};
		Registered += Asset->RegisterAssetTypeRaw(KMaterialLayerAssetTypeName,
			MakeAssetTypeDesc<FMaterialLayerAsset>(), std::move(Decode)) ? 1u : 0u;
	}
	{
		IAssetService::FAssetDecodeFn Decode = [this](std::span<const std::byte> Bytes) -> std::shared_ptr<const void>
		{
			auto Object = std::make_shared<FMaterialInstanceAsset>();
			std::lock_guard<std::mutex> Guard(AssetDecodeLock);
			EnsureReflection();
			if (!MaterialDetail::DeserializeInstance(GetArchiveService(), *Object,
					EMaterialCodecFormat::Binary, UnwrapMassetPayloadForCodec(Bytes)))
			{
				return nullptr;
			}
			return std::shared_ptr<const void>(std::move(Object));
		};
		Registered += Asset->RegisterAssetTypeRaw(KMaterialInstanceAssetTypeName,
			MakeAssetTypeDesc<FMaterialInstanceAsset>(), std::move(Decode)) ? 1u : 0u;
	}

	bAssetTypesRegistered = Registered > 0u;
	MAHO_LOG_INFO("Material",
		"`.masset` codecs published: {} of 3 (master / layer / instance) via the runtime asset hub", Registered);
}

void FMaterialModule::UnregisterAssetTypes()
{
	// A hosted decode closure's code lives in THIS DLL, so it MUST be withdrawn before the module unloads:
	// a leftover registration would be a dangling code pointer, not a leak.
	if (!bAssetTypesRegistered)
	{
		return;
	}
	if (IAssetService* const Asset = GetAssetService())
	{
		(void)Asset->UnregisterAssetType(KMaterialMasterAssetTypeName);
		(void)Asset->UnregisterAssetType(KMaterialLayerAssetTypeName);
		(void)Asset->UnregisterAssetType(KMaterialInstanceAssetTypeName);
	}
	bAssetTypesRegistered = false;
}

void FMaterialModule::Shutdown(FModuleContext& Context)
{
	Shutdown();
	(void)Context.Services.Unregister<IMaterialService>(static_cast<IMaterialService*>(this));
	if (bReflectionRegistered)
	{
		MaterialDetail::UnregisterMaterialReflection(GetReflectRegistry());
		bReflectionRegistered = false;
	}
	MAHO_LOG_INFO("Material", "uninstalled: every reflect type withdrawn, every GPU object released");
}

bool FMaterialModule::Initialize(const FMaterialServiceConfig& InConfig)
{
	Config = InConfig;

	// Clamp to the ABI the emitted GLSL declares (never silently overflow an array in the shader).
	//
	// R7A: the three ceilings are the SINGLE source in `Material/MaterialSsboCapacity.h` -- the same
	// constants that render the shader's `std430` array lengths and lay out the CPU regions -- so "the
	// config asked for more than the shader can address" is refused here instead of becoming a silent
	// truncation. The per-instance quota the analyzer enforces (`KMaterialSsboParamVec4PerInstance` /
	// `KMaterialSsboTextureRefsPerInstance`) is derived in that same header, so a config can never shrink
	// what ONE material may carry: `MaxParamVec4` / `MaxTextureRefs` bound the TABLE, not a slice.
	Config.MaxInstances   = (Config.MaxInstances == 0u) ? 1u
		: (std::min)(Config.MaxInstances, KMaterialSsboMaxInstances);
	Config.MaxParamVec4   = (Config.MaxParamVec4 < 16u) ? 16u
		: (std::min)(Config.MaxParamVec4, KMaterialSsboMaxParamVec4);
	Config.MaxTextureRefs = (Config.MaxTextureRefs < 16u) ? 16u
		: (std::min)(Config.MaxTextureRefs, KMaterialSsboMaxTextureRefs);
	if (Config.MaxCompilesPerPump == 0u)
	{
		Config.MaxCompilesPerPump = 1u;
	}

	Rhi    = GetRHI();
	Vfs    = GetVFS();

	// ── The parameter ring depth is the DEVICE's K, single-sourced ────────────────────────────────────
	//
	// M3 / F6.3 removed `IRenderService` from this module entirely: the ring depth is the DEVICE's
	// (`IRHI::GetFramesInFlight()`, which `IRenderService` itself forwards), the PSOs are created through
	// `IRHI::CreateGraphicsPipeline` / `CreateComputePipeline`, and nothing here needs a frame graph. The
	// configurable `FMaterialServiceConfig::FramesInFlight` and the `KMaxRingSlots = 16` clamp in
	// `MaterialParamBuffer` were the second and third sources of the same number; both are gone. A device
	// that reports no ring at all while one is installed is REFUSED here rather than clamped, because a
	// shallow material ring silently flushes a frame's parameters into another frame's buffer.
	const bool bDeviceLive = (Rhi != nullptr) && Rhi->IsInitialized();
	std::size_t RingDepth  = 0;
	if (bDeviceLive)
	{
		RingDepth = Rhi->GetFramesInFlight();
		if (RingDepth == 0)
		{
			MAHO_LOG_ERROR("Material", "Initialize refused: the device reports a ring depth of 0");
			return false;
		}
	}
	// With NO device there is no per-frame ring at all: the shadow copy is the only consumer (cook /
	// analysis / layout / cooked-registration tests), so exactly one entry exists. That is "no ring", not a
	// fallback depth chosen to make a number fit.
	FramesInFlight = (RingDepth != 0) ? RingDepth : 1u;

	bGpuReady = bDeviceLive;
	const bool bBufferOk = ParamBuffer.Initialize(bGpuReady ? Rhi : nullptr, FramesInFlight,
		Config.MaxInstances, Config.MaxParamVec4, Config.MaxTextureRefs,
		Config.bCreateDefaultTextures && bGpuReady);
	if (!bBufferOk)
	{
		MAHO_LOG_ERROR("Material", "the MaterialParamSSBO ring failed to initialize");
		// A failed ring is not addressable: back to "no ring" so no slot lookup can index a half-built one.
		FramesInFlight = 0;
		bGpuReady      = false;
		return false;
	}

	// The four reserved defaults get their REAL bindless slots: on HighEnd the table already holds the
	// textures other plugins registered first, so "slot 0" is emphatically NOT the white texel. A literal
	// 0..3 baked into a shader would sample a stranger's texture (and, on a half-built shadow atlas, an
	// Inf), which is exactly the bug this indirection removes.
	for (std::uint32_t Index = 0; Index < 4u; ++Index)
	{
		std::uint32_t Slot = ParamBuffer.GetDefaultBindlessSlot(Index);
		if (Slot == KInvalidBindlessIndex)
		{
			// Desktop: the reserved slots ARE 0..3 on the Set 0 fallback track.
			Slot = Index;
		}
		DefaultRefs[Index] = FMaterialTextureRef::Pack(Slot,
			EMaterialTextureSourceType::Bindless2D, static_cast<std::uint8_t>(ERHISamplerType::LinearRepeat),
			false, Index == FMaterialTextureRef::KDefaultNormalSlot, false);
	}

	// F3-F7 / M1: there is ONE shader cache in the process and it belongs to `ShaderProgram`. A material is
	// therefore just a PRODUCER of stage text: it hands `Config.DdcVirtualDirectory` to that cache's disk
	// layer (so a warm `/Saved/MaterialDDC` still answers a cold process) and never files a blob itself.
	// The call is best-effort here and re-attempted on the first compile, because the disk layer lives in
	// the fallback compiler a provider would install -- an order this plugin must not assume.
	bDdcDirectoryApplied = false;
	if (IShaderProgramLibrary* const ShaderLib = GetShaderProgramLibrary())
	{
		ApplyShaderCacheDirectory(*ShaderLib);
	}
	bInitialized = true;
	// `.masset` container support is OPTIONAL exactly like every other hub binding: with no `Asset` service
	// this is a no-op and the three `.mmat*` codecs keep working through `IMaterialService` alone.
	RegisterAssetTypes();

	MAHO_LOG_INFO("Material",
		"initialized: gpu={} framesInFlight={} instances={} paramVec4={} textureRefs={} shaderDdc={}",
		bGpuReady ? 1 : 0, FramesInFlight, Config.MaxInstances, Config.MaxParamVec4,
		Config.MaxTextureRefs,
		(Vfs != nullptr) ? Config.DdcVirtualDirectory.c_str() : "memory-only (no VFS service)");
	return true;
}

void FMaterialModule::Shutdown()
{
	UnregisterAssetTypes();
	// Back to "no ring" FIRST, including the early-out below: the depth is re-read from the device's K at
	// the next `Initialize`, and a half-built ring (a failed `Initialize`) must not stay addressable.
	FramesInFlight = 0;
	if (!bInitialized && Materials.empty() && Instances.empty())
	{
		return;
	}
	// The device may already be GONE (`RHI` uninstalls before this plugin in the host's teardown order). In
	// that case the handles are dropped, never destroyed: the device teardown already reclaimed them, and
	// calling into a dead `IRHI` would be a use-after-free rather than a leak.
	IRHI* const LiveRhi = GetRHI();
	const bool  bDeviceAlive = (LiveRhi != nullptr) && LiveRhi->IsInitialized();
	if (bDeviceAlive)
	{
		ShaderMaps.ReleasePipelines(*LiveRhi);
	}
	ParamBuffer.Shutdown(bDeviceAlive ? LiveRhi : nullptr);
	ShaderMaps.Reset();
	Materials.clear();
	Layers.clear();
	Instances.clear();
	FallbackVertexSpirv.clear();
	FallbackFragmentSpirv.clear();
	bFallbackShadersReady = false;
	NextMaterialIndex = 0;
	NextLayerIndex    = 0;
	NextInstanceIndex = 0;
	NextShadingBinId  = 1;
	FlushCount        = 0;
	// The next `Initialize` re-hands `Config.DdcVirtualDirectory` to whatever compiler is installed THEN.
	// The directory itself is NOT reset here: the unified cache belongs to `ShaderProgram`, and "Material
	// unloaded" is not a reason to move another consumer's disk layer.
	bDdcDirectoryApplied = false;
	bInitialized      = false;
	bGpuReady         = false;
}

bool FMaterialModule::IsGpuReady() const noexcept
{
	return bGpuReady;
}

std::uint32_t FMaterialModule::GetFeatureLevelValue() const noexcept
{
	return (Rhi != nullptr) ? static_cast<std::uint32_t>(Rhi->GetFeatureLevel()) : 0u;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Lookup
// ══════════════════════════════════════════════════════════════════════════════════════════════════

FMaterialRecord* FMaterialModule::FindMaterial(FMaterialHandle Handle) noexcept
{
	if (!Handle.IsValid() || Handle.Index >= Materials.size())
	{
		return nullptr;
	}
	FMaterialRecord& Record = Materials[Handle.Index];
	return (Record.bLive && Record.Generation == Handle.Generation) ? &Record : nullptr;
}

const FMaterialRecord* FMaterialModule::FindMaterial(FMaterialHandle Handle) const noexcept
{
	if (!Handle.IsValid() || Handle.Index >= Materials.size())
	{
		return nullptr;
	}
	const FMaterialRecord& Record = Materials[Handle.Index];
	return (Record.bLive && Record.Generation == Handle.Generation) ? &Record : nullptr;
}

FInstanceRecord* FMaterialModule::FindInstance(FMaterialInstanceHandle Handle) noexcept
{
	if (!Handle.IsValid() || Handle.Index >= Instances.size())
	{
		return nullptr;
	}
	FInstanceRecord& Record = Instances[Handle.Index];
	return (Record.bLive && Record.Generation == Handle.Generation) ? &Record : nullptr;
}

const FInstanceRecord* FMaterialModule::FindInstance(FMaterialInstanceHandle Handle) const noexcept
{
	if (!Handle.IsValid() || Handle.Index >= Instances.size())
	{
		return nullptr;
	}
	const FInstanceRecord& Record = Instances[Handle.Index];
	return (Record.bLive && Record.Generation == Handle.Generation) ? &Record : nullptr;
}

const FMaterialRecord* FMaterialModule::FindMaterialByHash(const FMaterialHash128& Hash) const noexcept
{
	for (const FMaterialRecord& Record : Materials)
	{
		if (Record.bLive && Record.ContentHash == Hash)
		{
			return &Record;
		}
	}
	return nullptr;
}

std::vector<const FMaterialLayerAsset*> FMaterialModule::ResolveLayers(
	const FMaterialAsset& Master) const
{
	std::vector<const FMaterialLayerAsset*> Resolved;
	Resolved.reserve(Master.Layers.size());
	for (const FMaterialLayerSlot& Slot : Master.Layers)
	{
		const FMaterialLayerAsset* Found = nullptr;
		for (const FLayerRecord& Record : Layers)
		{
			if (!Record.bLive)
			{
				continue;
			}
			if (Slot.LayerGuid.IsValid() && Record.Asset.Guid == Slot.LayerGuid)
			{
				Found = &Record.Asset;
				break;
			}
			if (!Slot.LayerName.empty() && Record.Asset.Name == Slot.LayerName)
			{
				Found = &Record.Asset;
				break;
			}
		}
		Resolved.push_back(Found);
	}
	return Resolved;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Layers
// ══════════════════════════════════════════════════════════════════════════════════════════════════

FMaterialLayerHandle FMaterialModule::RegisterLayer(const FMaterialLayerAsset& Layer)
{
	if (Layer.Name.empty() || Layers.size() >= KMaxLayers)
	{
		return {};
	}
	FLayerRecord Record;
	Record.bLive = true;
	Record.Generation = 1;
	Record.Asset = Layer;
	Layers.push_back(std::move(Record));

	FMaterialLayerHandle Handle;
	Handle.Index      = static_cast<std::uint32_t>(Layers.size() - 1u);
	Handle.Generation = 1;
	return Handle;
}

bool FMaterialModule::UpdateLayer(FMaterialLayerHandle Handle, const FMaterialLayerAsset& Layer)
{
	if (!Handle.IsValid() || Handle.Index >= Layers.size())
	{
		return false;
	}
	FLayerRecord& Record = Layers[Handle.Index];
	if (!Record.bLive || Record.Generation != Handle.Generation)
	{
		return false;
	}
	Record.Asset = Layer;
	// A layer change alters the parameter SCHEMA of every material that references it, so the affected
	// materials are invalidated (the next `PumpAsyncCompilations` recompiles them).
	for (FMaterialRecord& Material : Materials)
	{
		if (!Material.bLive)
		{
			continue;
		}
		for (const FMaterialLayerSlot& Slot : Material.Asset.Layers)
		{
			if (Slot.LayerGuid == Layer.Guid || (!Slot.LayerName.empty() && Slot.LayerName == Layer.Name))
			{
				for (const std::size_t JobIndex : Material.JobIndices)
				{
					ShaderMaps.Invalidate(JobIndex);
				}
				break;
			}
		}
	}
	return true;
}

bool FMaterialModule::UnregisterLayer(FMaterialLayerHandle Handle)
{
	if (!Handle.IsValid() || Handle.Index >= Layers.size())
	{
		return false;
	}
	FLayerRecord& Record = Layers[Handle.Index];
	if (!Record.bLive || Record.Generation != Handle.Generation)
	{
		return false;
	}
	Record.bLive = false;
	++Record.Generation; // bumping the generation makes every stale handle detectable
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Materials
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FMaterialModule::RegisterPermutations(FMaterialRecord& Record)
{
	Record.JobIndices.clear();

	// ── A COOKED record brings its own permutations, and `RegisterCookedMaterial` already filed them ──
	//
	// There is nothing to enumerate and nothing to compile: the cook decided which permutations exist (by
	// the same `ShouldCompileMaterialPermutation` rule this build applies) and what their bytecode is, and
	// `RegisterCookedMaterial` registered one READY job per entry with the SPIR-V it validated against the
	// loaded `ShaderLibrary.bin`. Re-enumerating here would enqueue PENDING jobs that a shipped process can
	// never compile. (`UpdateMaterial` clears `bCooked` first: a source hot reload of a cooked handle is a
	// real re-analysis, not a cook.)
	if (Record.bCooked)
	{
		return;
	}

	const FMaterialShaderLayout LayoutOfPermutations =
		EnumerateMaterialShaderLayout(Record.Asset, Record.Analysis);

	const bool bBindless = (Rhi != nullptr) && Rhi->GetCapabilities().bBindless;
	for (const FMaterialShaderPermutationKey& Permutation : LayoutOfPermutations.Permutations)
	{
		const FMaterialShaderKey Key = MakeShaderKeyFor(Record, Permutation.VertexFactoryType,
			Permutation.PassType, bBindless);
		const std::string DebugName = Record.Asset.Name + "_" + ToString(Permutation.VertexFactoryType)
			+ "_" + ToString(Permutation.PassType);
		Record.JobIndices.push_back(ShaderMaps.Register(Key, Permutation.VertexFactoryType,
			Permutation.PassType, bBindless, DebugName));
	}
}

std::size_t FMaterialModule::FillCookedJob(FMaterialRecord& Record,
	const FMaterialCookedPassProgram& Pass, const std::vector<std::uint32_t>& Vertex,
	const std::vector<std::uint32_t>& Fragment, const std::vector<std::uint32_t>& Compute)
{
	const FMaterialShaderKey Key = MakeShaderKeyFor(Record, Pass.VertexFactoryType, Pass.PassType,
		Pass.bBindless);
	const std::string DebugName = Record.Asset.Name + "_" + ToString(Pass.VertexFactoryType) + "_"
		+ ToString(Pass.PassType);
	const std::size_t JobIndex = ShaderMaps.Register(Key, Pass.VertexFactoryType, Pass.PassType,
		Pass.bBindless, DebugName);
	MaterialDetail::FMaterialShaderJob* Job = ShaderMaps.FindJob(JobIndex);
	if (Job == nullptr)
	{
		return JobIndex;
	}
	Job->VertexSpirv   = Vertex;
	Job->FragmentSpirv = Fragment;
	Job->ComputeSpirv  = Compute;
	// READY is the whole point: `PumpAsyncCompilations` skips it and `GetOrFallback*Pipeline` builds the
	// PSO from bytecode that was validated at LOAD time.
	Job->State = Job->HasAllStages() ? MaterialDetail::EMaterialShaderJobStateType::Ready
	                                 : MaterialDetail::EMaterialShaderJobStateType::Failed;
	if (Job->State == MaterialDetail::EMaterialShaderJobStateType::Failed)
	{
		Job->Diagnostic.bSuccess = false;
		Job->Diagnostic.Section  = "Template";
		Job->Diagnostic.Message  = "the cooked material has no module for ("
			+ std::string(ToString(Pass.VertexFactoryType)) + ", " + ToString(Pass.PassType) + ")";
	}
	return JobIndex;
}

FMaterialShaderKey FMaterialModule::MakeShaderKey(const FMaterialRecord& Record,
	EVertexFactoryType VFType, EMaterialPassType PassType, bool bBindless) const
{
	FMaterialShaderKey Key;
	Key.IRHash            = Record.ContentHash;
	Key.StaticParamHash   = ComputeMaterialStaticParamHash(Record.Asset);
	Key.EnvironmentHash   = ComputeMaterialEnvironmentHash(GetFeatureLevelValue());
	Key.VertexFactoryType = VFType;
	Key.PassType          = PassType;
	Key.FeatureLevel      = GetFeatureLevelValue();
	Key.RenderStateHash   = ComputeMaterialRenderStateHash(Record.Asset);
	if (bBindless)
	{
		// The bindless table is a different SET SHAPE, so it must be a different key.
		Key.RenderStateHash ^= 0x9E3779B9u;
	}
	Key.CompilerVersion      = KMaterialCompilerVersion;
	Key.TemplateVersion      = KMaterialTemplateVersion;
	Key.CoordinateConvention = KMaterialCoordinateConventionV1;
	return Key;
}

FMaterialShaderKey FMaterialModule::MakeShaderKeyFor(const FMaterialRecord& Record,
	EVertexFactoryType VFType, EMaterialPassType PassType, bool bBindless) const
{
	FMaterialShaderKey Key = MakeShaderKey(Record, VFType, PassType, bBindless);
	if (Record.bCooked)
	{
		// A cooked module is platform-specific, not tier-specific: the SAME `.mcmat` is loaded on a
		// Desktop and a HighEnd machine (the platform section decides), so folding the live feature level
		// into the job identity would put one material in two slots and the second lookup would rebuild
		// the PSO from an empty job.
		Key.FeatureLevel    = 0u;
		Key.EnvironmentHash = ComputeMaterialEnvironmentHash(0u);
	}
	return Key;
}

FMaterialHandle FMaterialModule::InsertRecord(FMaterialRecord&& Record)
{
	// Reuse a dead slot when one exists so a hot-reload loop never grows the table.
	std::uint32_t Index = 0;
	bool          bReused = false;
	for (std::size_t Candidate = 0; Candidate < Materials.size(); ++Candidate)
	{
		if (!Materials[Candidate].bLive)
		{
			Index   = static_cast<std::uint32_t>(Candidate);
			bReused = true;
			break;
		}
	}
	if (!bReused)
	{
		Index = static_cast<std::uint32_t>(Materials.size());
		Materials.push_back(FMaterialRecord{});
	}
	const std::uint32_t Generation = Materials[Index].Generation + 1u;
	Record.Generation = Generation;
	Materials[Index]  = std::move(Record);

	FMaterialHandle Handle;
	Handle.Index      = Index;
	Handle.Generation = Generation;
	return Handle;
}

FMaterialHandle FMaterialModule::RegisterMaterial(const FMaterialAsset& Master,
	FMaterialCompileDiagnostic* OutDiag)
{
	if (OutDiag != nullptr)
	{
		*OutDiag = FMaterialCompileDiagnostic{};
	}

#if defined(MAHO_SPIRV_ONLY) && MAHO_SPIRV_ONLY
	// ── G-R: a SPIR-V-only build accepts COOKED materials only ────────────────────────────────────
	//
	// A source `.mmat` cannot even be turned into a shader map in this configuration: the analyser and the
	// GLSL emitter are cook-side passes that no module in this tree provides, and whose registration this
	// module refuses outright -- see `RegisterFallbackCompiler` below. The branch below is therefore
	// COMPILED OUT, not merely unreachable, so no code path here can reach a compiler type.
	//
	// The refusal names the supported alternative instead of the missing one, because "register the baked
	// `.mcmat`" is what a shipped build must do and what `MahoShaderCook --content-dir` produces.
	(void)Master;
	if (OutDiag != nullptr)
	{
		OutDiag->bSuccess = false;
		OutDiag->Section  = "Template";
		OutDiag->Message  = "MAHO_SPIRV_ONLY build accepts only cooked .mcmat materials";
	}
	MAHO_LOG_ERROR("Material",
		"source material registration REFUSED: a MAHO_SPIRV_ONLY build accepts only cooked `.mcmat` "
		"records (register them through RegisterCookedMaterialBytes)");
	return {};
#else
	if (Materials.size() >= KMaxMaterials)
	{
		if (OutDiag != nullptr)
		{
			OutDiag->bSuccess = false;
			OutDiag->Section  = "Template";
			OutDiag->Message  = "the material table is full";
		}
		return {};
	}

	// ── The source path needs a provider; a shipped process has none and that is not an error ──────
	//
	// A source `.mmat` is analysed, laid out and emitted by a fallback compiler that would have
	// reverse-registered itself into this service at ITS `Startup()`. No module in this tree does, so the
	// honest answer to "register a source material" is a REFUSAL with a message that names the mechanism --
	// never a crash, never a silent half-registration, and never a hidden compile in a Runtime module.
	if (FallbackCompiler == nullptr)
	{
		if (OutDiag != nullptr)
		{
			OutDiag->bSuccess = false;
			OutDiag->Section  = "Template";
			OutDiag->Message  = "no IMaterialFallbackCompiler is installed: analysing a source `.mmat` is "
				"a cook-side pass this build does not provide. Register cooked `.mcmat` records via "
				"RegisterCookedMaterialBytes instead.";
		}
		MAHO_LOG_ERROR("Material", "material '{}' refused: no material compiler is installed (this build "
			"loads cooked `.mcmat` records)", Master.Name);
		return {};
	}

	const std::vector<const FMaterialLayerAsset*> ResolvedLayers = ResolveLayers(Master);
	FMaterialStaticAnalysisResult Analysis{};
	FMaterialParamLayout          Layout{};
	FMaterialHash128              ContentHash{};
	FMaterialCompileDiagnostic    AnalysisDiag{};
	if (!FallbackCompiler->AnalyzeAndBuildLayout(Master, ResolvedLayers, Analysis, Layout, ContentHash,
			&AnalysisDiag))
	{
		if (OutDiag != nullptr)
		{
			*OutDiag = AnalysisDiag;
		}
		MAHO_LOG_ERROR("Material", "material '{}' rejected: {} (section {} line {})", Master.Name,
			AnalysisDiag.Message, AnalysisDiag.Section, AnalysisDiag.Line);
		return {};
	}

	FMaterialRecord Record;
	Record.bLive       = true;
	Record.Generation  = 1;
	Record.Asset       = Master;
	Record.Analysis    = Analysis;
	Record.Layout      = Layout;
	Record.ContentHash = ContentHash;
	Record.ResolvedLayers.reserve(ResolvedLayers.size());
	for (const FMaterialLayerAsset* Layer : ResolvedLayers)
	{
		if (Layer != nullptr)
		{
			Record.ResolvedLayers.push_back(*Layer);
		}
	}

	const FMaterialHandle Handle = InsertRecord(std::move(Record));
	FMaterialRecord&      Stored = Materials[Handle.Index];
	RegisterPermutations(Stored);

	if (OutDiag != nullptr)
	{
		OutDiag->bSuccess = true;
	}
	MAHO_LOG_INFO("Material",
		"registered '{}': shadingModel={} blend={} usage=0x{:x} params(vec4={} tex={} bool={}) "
		"permutations={}",
		Stored.Asset.Name, ToString(Stored.Asset.ShadingModel), ToString(Stored.Asset.BlendMode),
		static_cast<std::uint32_t>(Stored.Asset.UsageFlags), Stored.Layout.ParamVec4Count,
		Stored.Layout.TextureParamCount, Stored.Layout.BoolParamCount, Stored.JobIndices.size());
	return Handle;
#endif
}

bool FMaterialModule::UpdateMaterial(FMaterialHandle Handle, const FMaterialAsset& Master,
	FMaterialCompileDiagnostic* OutDiag)
{
	if (OutDiag != nullptr)
	{
		*OutDiag = FMaterialCompileDiagnostic{};
	}

#if defined(MAHO_SPIRV_ONLY) && MAHO_SPIRV_ONLY
	// ── G-R: a hot reload of SOURCE is a dev/editor facility and does not exist in a ship build ───
	//
	// Same reasoning as `RegisterMaterial`: re-analysing a `.mmat` needs a provider, and this configuration
	// compiles that path out entirely. A shipped process changes a material by registering the newly baked
	// `.mcmat` (which REPLACES the record), never by re-reading source.
	(void)Handle;
	(void)Master;
	if (OutDiag != nullptr)
	{
		OutDiag->bSuccess = false;
		OutDiag->Section  = "Template";
		OutDiag->Message  = "MAHO_SPIRV_ONLY build accepts only cooked .mcmat materials";
	}
	MAHO_LOG_ERROR("Material",
		"source material hot reload REFUSED: a MAHO_SPIRV_ONLY build accepts only cooked `.mcmat` "
		"records (re-register the new baked record instead)");
	return false;
#else
	FMaterialRecord* Existing = FindMaterial(Handle);
	if (Existing == nullptr)
	{
		return false;
	}
	if (FallbackCompiler == nullptr)
	{
		// A hot reload RE-ANALYZES the source, so it needs the compiler exactly like `RegisterMaterial`.
		// The old material keeps serving: a missing compiler must never unshade a live level.
		if (OutDiag != nullptr)
		{
			OutDiag->bSuccess = false;
			OutDiag->Section  = "Template";
			OutDiag->Message  = "no IMaterialFallbackCompiler is installed: a source hot reload needs a "
				"provider (a shipped process hot reloads by re-registering a `.mcmat`)";
		}
		return false;
	}

	const std::vector<const FMaterialLayerAsset*> ResolvedLayers = ResolveLayers(Master);
	FMaterialStaticAnalysisResult Analysis{};
	FMaterialParamLayout          Layout{};
	FMaterialHash128              ContentHash{};
	FMaterialCompileDiagnostic    AnalysisDiag{};
	if (!FallbackCompiler->AnalyzeAndBuildLayout(Master, ResolvedLayers, Analysis, Layout, ContentHash,
			&AnalysisDiag))
	{
		if (OutDiag != nullptr)
		{
			*OutDiag = AnalysisDiag;
		}
		// The OLD material keeps serving: a rejected hot reload must never leave the level unshaded.
		return false;
	}

	// Hot reload: the previous permutations stay `Ready` (and keep drawing) until the new ones compile,
	// which is exactly the "keep the last good PSO" contract.
	//
	// A COOKED handle that is updated from SOURCE becomes a SOURCE record: `bCooked` and the cooked pass
	// table are cleared FIRST, so `RegisterPermutations` enumerates and enqueues instead of skipping.
	Existing->bCooked     = false;
	Existing->CookedPasses.clear();
	Existing->Asset       = Master;
	Existing->Analysis    = Analysis;
	Existing->Layout      = Layout;
	Existing->ContentHash = ContentHash;
	Existing->ResolvedLayers.clear();
	for (const FMaterialLayerAsset* Layer : ResolvedLayers)
	{
		if (Layer != nullptr)
		{
			Existing->ResolvedLayers.push_back(*Layer);
		}
	}
	RegisterPermutations(*Existing);
	// A hot reload RE-VERIFIES every permutation even when the content hash did not move: the ShaderDDC
	// makes that cheap, and it is what proves a replaced emitter still honours the distillation.
	for (const std::size_t JobIndex : Existing->JobIndices)
	{
		ShaderMaps.Invalidate(JobIndex);
	}

	if (OutDiag != nullptr)
	{
		OutDiag->bSuccess = true;
	}
	return true;
#endif
}

bool FMaterialModule::UnregisterMaterial(FMaterialHandle Handle)
{
	FMaterialRecord* Record = FindMaterial(Handle);
	if (Record == nullptr)
	{
		return false;
	}
	Record->bLive = false;
	++Record->Generation;
	return true;
}

bool FMaterialModule::GetMaterial(FMaterialHandle Handle, FMaterialAsset& OutMaster) const
{
	const FMaterialRecord* Record = FindMaterial(Handle);
	if (Record == nullptr)
	{
		return false;
	}
	OutMaster = Record->Asset;
	return true;
}

bool FMaterialModule::GetMaterialContentHash(FMaterialHandle Handle,
	FMaterialHash128& OutContentHash) const
{
	const FMaterialRecord* Record = FindMaterial(Handle);
	if (Record == nullptr)
	{
		return false;
	}
	OutContentHash = Record->ContentHash;
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Cooked materials (M3 / F6.3) -- the SHIP path: no compiler, no emitter, no GLSL
// ══════════════════════════════════════════════════════════════════════════════════════════════════

FMaterialHandle FMaterialModule::RegisterCookedMaterial(const FMaterialCooked& Cooked,
	FMaterialCompileDiagnostic* OutDiag)
{
	if (OutDiag != nullptr)
	{
		*OutDiag = FMaterialCompileDiagnostic{};
	}
	if (Materials.size() >= KMaxMaterials)
	{
		if (OutDiag != nullptr)
		{
			OutDiag->bSuccess = false;
			OutDiag->Section  = "Template";
			OutDiag->Message  = "the material table is full";
		}
		return {};
	}

	// ── 1) Which platform are we? A `.mcmat` that carries no section for THIS device cannot be used ──
	//
	// The mapping is the device tier (`GetDeviceShaderPlatform`), the same one every shader compile uses;
	// a process with no device has no target and therefore refuses rather than guessing (a guessed target
	// would hand the pipeline modules compiled for another SPIR-V version).
	EShaderPlatformType Platform{};
	if (!GetDeviceShaderPlatform(Platform))
	{
		if (OutDiag != nullptr)
		{
			OutDiag->bSuccess = false;
			OutDiag->Section  = "Template";
			OutDiag->Message  = "cannot register a cooked material without a device: no RHI service is "
				"installed, so the SPIR-V target platform is unknown";
		}
		return {};
	}
	const FMaterialCookedPlatformEntry* const PlatformEntry = Cooked.FindPlatform(Platform);
	if (PlatformEntry == nullptr)
	{
		if (OutDiag != nullptr)
		{
			OutDiag->bSuccess = false;
			OutDiag->Section  = "Template";
			OutDiag->Message  = std::string("the cooked material '") + Cooked.Name + "' has no section for "
				+ ToString(Platform) + ": it was baked for a different platform and must be re-cooked";
		}
		MAHO_LOG_ERROR("Material", "cooked material '{}' refused: no {} section", Cooked.Name,
			ToString(Platform));
		return {};
	}
	if (PlatformEntry->Passes.empty())
	{
		if (OutDiag != nullptr)
		{
			OutDiag->bSuccess = false;
			OutDiag->Section  = "Template";
			OutDiag->Message  = std::string("the cooked material '") + Cooked.Name + "' has an EMPTY pass "
				"table for " + ToString(Platform);
		}
		return {};
	}

	// ── 2) EVERY non-empty key must resolve in the loaded library (contract §4.1 rule 3) ─────────────
	//
	// This is the whole reason `.mcmat` loading is safe: a material that is out of sync with
	// `ShaderLibrary.bin` is rejected AT LOAD TIME with the offending key in hex, instead of painting a
	// hole (or, worse, falling back to a checkerboard) on the first frame it is drawn.
	IShaderProgramLibrary* const ShaderLib = GetShaderProgramLibrary();
	if (ShaderLib == nullptr)
	{
		if (OutDiag != nullptr)
		{
			OutDiag->bSuccess = false;
			OutDiag->Section  = "Template";
			OutDiag->Message  = std::string("cannot register the cooked material '") + Cooked.Name
				+ "': the ShaderProgram service is not installed, so no FProgramKey can be resolved";
		}
		return {};
	}

	if (Cooked.Layout.Slots.size() != Cooked.Defaults.size())
	{
		if (OutDiag != nullptr)
		{
			OutDiag->bSuccess = false;
			OutDiag->Section  = "Template";
			OutDiag->Message  = std::string("the cooked material '") + Cooked.Name + "' is internally "
				"inconsistent: " + std::to_string(Cooked.Layout.Slots.size()) + " layout slot(s) but "
				+ std::to_string(Cooked.Defaults.size()) + " authored default(s)";
		}
		return {};
	}

	if (!Cooked.ContentHash.IsValid())
	{
		// A zero content hash would match EVERY other zero-hash record in `FindMaterialByHash`, which is
		// how a job would be answered with another material's bytecode. A real cook always hashes.
		if (OutDiag != nullptr)
		{
			OutDiag->bSuccess = false;
			OutDiag->Section  = "Template";
			OutDiag->Message  = std::string("the cooked material '") + Cooked.Name + "' carries an INVALID "
				"(zero) content hash: it cannot be told apart from another such record";
		}
		return {};
	}

	struct FStagedPass
	{
		std::vector<std::uint32_t> Vertex;
		std::vector<std::uint32_t> Fragment;
		std::vector<std::uint32_t> Compute;
	};
	std::vector<FStagedPass> Staged;
	Staged.resize(PlatformEntry->Passes.size());

	const auto AcquireStage = [&](const FProgramKey& Key, std::vector<std::uint32_t>& OutWords) -> bool
	{
		if (!Key.IsValid())
		{
			return true; // a stage this pass does not have
		}
		std::span<const std::uint32_t> Words;
		if (!ShaderLib->Acquire(Key, Platform, Words) || Words.empty())
		{
			return false;
		}
		OutWords.assign(Words.begin(), Words.end());
		return true;
	};

	for (std::size_t PassIndex = 0; PassIndex < PlatformEntry->Passes.size(); ++PassIndex)
	{
		const FMaterialCookedPassProgram& Pass = PlatformEntry->Passes[PassIndex];
		FStagedPass& StagedPass = Staged[PassIndex];
		const bool bAllPresent = (!Pass.VertexKey.IsValid() || AcquireStage(Pass.VertexKey, StagedPass.Vertex))
			&& (!Pass.FragmentKey.IsValid() || AcquireStage(Pass.FragmentKey, StagedPass.Fragment))
			&& (!Pass.ComputeKey.IsValid() || AcquireStage(Pass.ComputeKey, StagedPass.Compute));
		const bool bStagesComplete = (Pass.PassType == EMaterialPassType::MaterialShading)
			? !StagedPass.Compute.empty()
			: (!StagedPass.Vertex.empty() && !StagedPass.Fragment.empty());
		if (!bAllPresent || !bStagesComplete)
		{
			if (OutDiag != nullptr)
			{
				OutDiag->bSuccess = false;
				OutDiag->Section  = "Template";
				OutDiag->Message  = std::string("the cooked material '") + Cooked.Name + "' pass ("
					+ ToString(Pass.VertexFactoryType) + ", " + ToString(Pass.PassType) + ") of "
					+ ToString(Platform) + " is NOT in the loaded ShaderLibrary (vertex="
					+ Pass.VertexKey.ToHexString() + " fragment=" + Pass.FragmentKey.ToHexString()
					+ " compute=" + Pass.ComputeKey.ToHexString()
					+ "): re-cook the material against this build's shader library";
			}
			MAHO_LOG_ERROR("Material", "cooked material '{}' refused: a FProgramKey of ({}, {}) is missing "
				"from the loaded ShaderLibrary", Cooked.Name, ToString(Pass.VertexFactoryType),
				ToString(Pass.PassType));
			return {};
		}
	}

	// ── 3) Publish the record: the asset is REBUILT from the cooked tables (no source, no code) ───────
	FMaterialRecord Record;
	Record.bLive       = true;
	Record.Generation  = 1;
	Record.Asset       = MakeMaterialAssetFromCooked(Cooked);
	Record.Analysis    = Cooked.Analysis;
	Record.Layout      = Cooked.Layout;
	Record.ContentHash = Cooked.ContentHash;
	Record.bCooked     = true;
	Record.CookedPasses = PlatformEntry->Passes;

	const FMaterialHandle Handle = InsertRecord(std::move(Record));
	FMaterialRecord&      Stored = Materials[Handle.Index];

	// The layer assets are NOT restored into `Staged`/`ResolvedLayers`: a cooked record carries no layer
	// CODE, so an instance's values come from the flattened schema in `Stored.Asset.Params`, which
	// `MakeMaterialAssetFromCooked` rebuilt from the frozen layout.
	for (std::size_t PassIndex = 0; PassIndex < Stored.CookedPasses.size(); ++PassIndex)
	{
		Stored.JobIndices.push_back(FillCookedJob(Stored, Stored.CookedPasses[PassIndex],
			Staged[PassIndex].Vertex, Staged[PassIndex].Fragment, Staged[PassIndex].Compute));
	}

	if (OutDiag != nullptr)
	{
		OutDiag->bSuccess = true;
	}
	MAHO_LOG_INFO("Material",
		"registered COOKED '{}' for {}: shadingModel={} blend={} passes={} params(vec4={} tex={} bool={}) "
		"-- zero compiler in this process",
		Stored.Asset.Name, ToString(Platform), ToString(Stored.Asset.ShadingModel),
		ToString(Stored.Asset.BlendMode), Stored.CookedPasses.size(), Stored.Layout.ParamVec4Count,
		Stored.Layout.TextureParamCount, Stored.Layout.BoolParamCount);
	return Handle;
}

FMaterialHandle FMaterialModule::RegisterCookedMaterialBytes(std::span<const std::byte> McmatBytes,
	FMaterialCompileDiagnostic* OutDiag)
{
	if (OutDiag != nullptr)
	{
		*OutDiag = FMaterialCompileDiagnostic{};
	}

	FMaterialCooked               Cooked;
	EMaterialCookedErrorType      DecodeError = EMaterialCookedErrorType::None;
	if (!DeserializeMaterialCooked(McmatBytes, Cooked, &DecodeError))
	{
		if (OutDiag != nullptr)
		{
			OutDiag->bSuccess = false;
			OutDiag->Section  = "Template";
			OutDiag->Message  = std::string("the `.mcmat` image was rejected (")
				+ ToString(DecodeError) + "): "
				+ std::to_string(McmatBytes.size()) + " byte(s), MHMC v"
				+ std::to_string(KMaterialCookedVersion);
		}
		MAHO_LOG_ERROR("Material", "`.mcmat` rejected: {} ({} bytes)", ToString(DecodeError),
			McmatBytes.size());
		return {};
	}
	return RegisterCookedMaterial(Cooked, OutDiag);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The reverse-registered compiler ABI (`IMaterial.h`; nothing in this tree registers one)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FMaterialModule::HasFallbackCompiler() const noexcept
{
	return FallbackCompiler != nullptr;
}

bool FMaterialModule::RegisterFallbackCompiler(IMaterialFallbackCompiler* Compiler)
{
	if (Compiler == nullptr)
	{
		return false;
	}
#if defined(MAHO_SPIRV_ONLY) && MAHO_SPIRV_ONLY
	// ── G-R: a SPIR-V-only build REFUSES every fallback-compiler registration ──────────────────────
	//
	// A Shipping build has no source path at all, so this is the second, independent guarantee: even a
	// hand-copied provider cannot install itself here. With `FallbackCompiler` permanently `nullptr`,
	// `HasFallbackCompiler()` answers `false` -- the observable the acceptance gate reads -- and the
	// source-`.mmat` half of this module does not exist.
	(void)Compiler;
	MAHO_LOG_ERROR("Material",
		"RegisterFallbackCompiler REFUSED: this is a MAHO_SPIRV_ONLY build, which has no material compiler "
		"(every material must arrive as a cooked `.mcmat` record)");
	return false;
#else
	if (FallbackCompiler == Compiler)
	{
		return false;
	}
	if (FallbackCompiler != nullptr)
	{
		// Two compilers for one service would make "which emitter produced this material" ambiguous, and a
		// job table keyed by one of them would silently serve the other's bytecode.
		MAHO_LOG_ERROR("Material", "a material fallback compiler is ALREADY registered: a second one is "
			"refused (unregister the first, or install only one compiler plugin)");
		return false;
	}
	FallbackCompiler = Compiler;
	MAHO_LOG_INFO("Material", "a material fallback compiler registered: source `.mmat` analysis, GLSL "
		"emission and per-permutation compilation are available in this process");
	return true;
#endif
}

bool FMaterialModule::UnregisterFallbackCompiler(IMaterialFallbackCompiler* Compiler)
{
	if (Compiler == nullptr || FallbackCompiler != Compiler)
	{
		return false;
	}
	FallbackCompiler = nullptr;
	// The compiler's code lives in the DLL that is about to unload, so nothing may keep a job that will
	// call it: the jobs stay registered but `CompileOneJob` now refuses with a diagnostic instead of
	// calling through a dangling vtable.
	MAHO_LOG_INFO("Material", "the material fallback compiler unregistered: this process is now in the "
		"cooked-only (ship) shape");
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Instances
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FMaterialModule::ResolveInstanceValues(FInstanceRecord& Instance,
	const FMaterialRecord& Material) const
{
	Instance.Layout      = Material.Layout;
	Instance.ParamValues.assign((std::max)(Material.Layout.ParamVec4Count, 1u),
		FVec4{ 0.0f, 0.0f, 0.0f, 0.0f });
	// EVERY instance owns at least the four reserved texture slots, so the built-in surface builder's
	// `PARAM_BaseColorTexture` / `PARAM_NormalTexture` / `PARAM_OrmTexture` always resolve to a real texel.
	Instance.TextureValues.assign((std::max)(Material.Layout.TextureParamCount, 4u),
		FMaterialTextureRef{});
	for (std::uint32_t Index = 0; Index < 4u; ++Index)
	{
		Instance.TextureValues[Index] = DefaultRefs[Index];
	}
	Instance.CustomData.assign(4u, FVec4{ 0.0f, 0.0f, 0.0f, 0.0f });
	Instance.BoolBits = 0u;

	// ── L0 defaults ────────────────────────────────────────────────────────────────────────────────
	for (const FMaterialParamDesc& Param : Material.Asset.Params)
	{
		if (Param.bDeprecated)
		{
			continue;
		}
		const FMaterialParamSlot* Slot = Material.Layout.FindSlot(Param.Name);
		if (Slot == nullptr)
		{
			continue;
		}
		if (Slot->TextureSlotIndex != KMaterialInvalidSlot)
		{
			// A texture default is a GUID resolved by the asset layer; until then the reserved white slot
			// stands in, so a shader never samples an unbound descriptor.
			Instance.TextureValues[Slot->TextureSlotIndex] =
				FMaterialTextureRef::MakeDefault(FMaterialTextureRef::KDefaultWhiteSlot);
			continue;
		}
		if (Slot->BoolBitIndex != KMaterialInvalidSlot)
		{
			if (Param.DefaultBool)
			{
				Instance.BoolBits |= (1u << Slot->BoolBitIndex);
			}
			continue;
		}
		// Numeric: write the default components at the frozen address.
		const std::uint32_t Components = Slot->GetComponentCount();
		const float Defaults[4] = { Param.DefaultFloat4.X, Param.DefaultFloat4.Y, Param.DefaultFloat4.Z,
			Param.DefaultFloat4.W };
		std::uint32_t Linear = (Slot->Vec4Offset * 4u) + Slot->ComponentOffset;
		for (std::uint32_t Component = 0; Component < Components && Component < 4u; ++Component)
		{
			const std::uint32_t Row = Linear >> 2u;
			const std::uint32_t Lane = Linear & 3u;
			if (Row >= Instance.ParamValues.size())
			{
				break;
			}
			float* Target = &Instance.ParamValues[Row].X;
			Target[Lane] = Defaults[Component];
			++Linear;
		}
	}

	// A texture parameter with no default still points at the reserved white slot (never at garbage).
	for (FMaterialTextureRef& Reference : Instance.TextureValues)
	{
		if (!Reference.IsValid())
		{
			Reference = DefaultRefs[0];
		}
	}

	// ── L2 overrides ──────────────────────────────────────────────────────────────────────────────
	for (const FMaterialScalarOverride& Override : Instance.Asset.ScalarOverrides)
	{
		const FMaterialParamSlot* Slot = Material.Layout.FindSlot(Override.Name);
		if (Slot == nullptr || Slot->GetComponentCount() == 0u)
		{
			continue;
		}
		const std::uint32_t Linear = (Slot->Vec4Offset * 4u) + Slot->ComponentOffset;
		if ((Linear >> 2u) < Instance.ParamValues.size())
		{
			float* Target = &Instance.ParamValues[Linear >> 2u].X;
			Target[Linear & 3u] = Override.Value;
		}
	}
	for (const FMaterialVectorOverride& Override : Instance.Asset.VectorOverrides)
	{
		const FMaterialParamSlot* Slot = Material.Layout.FindSlot(Override.Name);
		if (Slot == nullptr)
		{
			continue;
		}
		const std::uint32_t Components = Slot->GetComponentCount();
		if (Components == 0u)
		{
			continue;
		}
		const float Values[4] = { Override.Value.X, Override.Value.Y, Override.Value.Z, Override.Value.W };
		std::uint32_t Linear = (Slot->Vec4Offset * 4u) + Slot->ComponentOffset;
		for (std::uint32_t Component = 0; Component < Components && Component < 4u; ++Component)
		{
			const std::uint32_t Row = Linear >> 2u;
			if (Row < Instance.ParamValues.size())
			{
				float* Target = &Instance.ParamValues[Row].X;
				Target[Linear & 3u] = Values[Component];
			}
			++Linear;
		}
	}
	for (const FMaterialIntOverride& Override : Instance.Asset.IntOverrides)
	{
		const FMaterialParamSlot* Slot = Material.Layout.FindSlot(Override.Name);
		if (Slot == nullptr || Slot->Type != EMaterialParamType::Int)
		{
			continue;
		}
		// Bit-exact: the shader reads it back through `floatBitsToInt`, so no integer magnitude is lost.
		const float Stored = std::bit_cast<float>(Override.Value);
		const std::uint32_t Linear = (Slot->Vec4Offset * 4u) + Slot->ComponentOffset;
		if ((Linear >> 2u) < Instance.ParamValues.size())
		{
			float* Target = &Instance.ParamValues[Linear >> 2u].X;
			Target[Linear & 3u] = Stored;
		}
	}
	for (const FMaterialBoolOverride& Override : Instance.Asset.BoolOverrides)
	{
		const FMaterialParamSlot* Slot = Material.Layout.FindSlot(Override.Name);
		if (Slot == nullptr || Slot->BoolBitIndex == KMaterialInvalidSlot)
		{
			continue;
		}
		if (Override.Value)
		{
			Instance.BoolBits |= (1u << Slot->BoolBitIndex);
		}
		else
		{
			Instance.BoolBits &= ~(1u << Slot->BoolBitIndex);
		}
	}
	for (const FMaterialTextureOverride& Override : Instance.Asset.TextureOverrides)
	{
		const FMaterialParamSlot* Slot = Material.Layout.FindSlot(Override.Name);
		if (Slot == nullptr || Slot->TextureSlotIndex == KMaterialInvalidSlot)
		{
			continue;
		}
		Instance.TextureValues[Slot->TextureSlotIndex] = Override.Reference.IsValid()
			? Override.Reference
			: FMaterialTextureRef::MakeDefault();
	}
	for (std::size_t Index = 0; Index < Instance.Asset.CustomData.size() && Index < 4u; ++Index)
	{
		Instance.CustomData[Index] = Instance.Asset.CustomData[Index];
	}

	// ── The header's bit flags ────────────────────────────────────────────────────────────────────
	std::uint32_t Flags = 0;
	if (Material.Asset.bTwoSided)
	{
		Flags |= static_cast<std::uint32_t>(EMaterialGpuFlagType::TwoSided);
	}
	if (Material.Asset.BlendMode == EMaterialBlendModeType::Masked)
	{
		Flags |= static_cast<std::uint32_t>(EMaterialGpuFlagType::Masked);
	}
	if (Material.Analysis.bUsesRvtTerrainBlend)
	{
		Flags |= static_cast<std::uint32_t>(EMaterialGpuFlagType::RvtBlend);
	}
	if (Material.Analysis.bUsesClearCoat)
	{
		Flags |= static_cast<std::uint32_t>(EMaterialGpuFlagType::ClearCoat);
	}
	if (Material.Analysis.bUsesFuzz)
	{
		Flags |= static_cast<std::uint32_t>(EMaterialGpuFlagType::Fuzz);
	}
	if (Material.Analysis.bUsesAnisotropy)
	{
		Flags |= static_cast<std::uint32_t>(EMaterialGpuFlagType::Anisotropy);
	}
	if (Material.Asset.Outline.bEnabled)
	{
		Flags |= static_cast<std::uint32_t>(EMaterialGpuFlagType::Outline);
	}
	switch (Material.Asset.ShadingModel)
	{
	case EShadingModelType::WaterOptical:
		Flags |= static_cast<std::uint32_t>(EMaterialGpuFlagType::WaterOptical);
		break;
	case EShadingModelType::SubsurfaceFoliage:
		Flags |= static_cast<std::uint32_t>(EMaterialGpuFlagType::Foliage);
		break;
	case EShadingModelType::Unlit:
		Flags |= static_cast<std::uint32_t>(EMaterialGpuFlagType::Unlit);
		break;
	case EShadingModelType::CustomLighting:
		Flags |= static_cast<std::uint32_t>(EMaterialGpuFlagType::CustomLighting);
		break;
	default:
		break;
	}
	Instance.MaterialFlags = Flags;
}

FMaterialInstanceHandle FMaterialModule::CreateInstance(const FMaterialInstanceAsset& InstanceDesc)
{
	if (Instances.size() >= KMaxInstances)
	{
		return {};
	}

	// Resolve the parent: an explicit handle wins, otherwise the guid is looked up.
	FMaterialHandle Parent = InstanceDesc.ParentMaterialHandle;
	if (FindMaterial(Parent) == nullptr && InstanceDesc.ParentGuid.IsValid())
	{
		for (std::size_t Index = 0; Index < Materials.size(); ++Index)
		{
			if (Materials[Index].bLive && Materials[Index].Asset.Guid == InstanceDesc.ParentGuid)
			{
				Parent.Index      = static_cast<std::uint32_t>(Index);
				Parent.Generation = Materials[Index].Generation;
				break;
			}
		}
	}
	const FMaterialRecord* Material = FindMaterial(Parent);
	if (Material == nullptr)
	{
		return {};
	}

	FInstanceRecord Record;
	Record.bLive  = true;
	Record.Generation = 1;
	Record.Asset  = InstanceDesc;
	Record.Parent = Parent;
	Record.ShadingBinId = NextShadingBinId;
	NextShadingBinId = (NextShadingBinId + 1u) % KMaxShadingBins;
	if (NextShadingBinId == 0u)
	{
		NextShadingBinId = 1u;
	}
	ResolveInstanceValues(Record, *Material);
	Record.GpuIndex = ParamBuffer.AllocateInstance();
	if (Record.GpuIndex < 0)
	{
		MAHO_LOG_ERROR("Material", "no free MaterialParamSSBO slot for instance '{}'",
			InstanceDesc.Name);
		return {};
	}

	std::uint32_t Index = 0;
	bool          bReused = false;
	for (std::size_t Candidate = 0; Candidate < Instances.size(); ++Candidate)
	{
		if (!Instances[Candidate].bLive)
		{
			Index   = static_cast<std::uint32_t>(Candidate);
			bReused = true;
			break;
		}
	}
	if (!bReused)
	{
		Index = static_cast<std::uint32_t>(Instances.size());
		Instances.push_back(FInstanceRecord{});
	}
	const std::uint32_t Generation = Instances[Index].Generation + 1u;
	Record.Generation = Generation;
	Instances[Index]  = std::move(Record);
	UploadInstance(Instances[Index], *Material);

	FMaterialInstanceHandle Handle;
	Handle.Index      = Index;
	Handle.Generation = Generation;
	return Handle;
}

void FMaterialModule::UploadInstance(FInstanceRecord& Instance, const FMaterialRecord& Material)
{
	if (Instance.GpuIndex < 0)
	{
		return;
	}
	FMaterialGpuHeader Header;
	// Each instance owns a FIXED slice of the parameter region (the analyzer guaranteed the schema fits), so
	// a value edit never moves a neighbour's data.
	Header.ParamVec4Offset  = static_cast<std::uint32_t>(Instance.GpuIndex)
		* KMaterialSsboParamVec4PerInstance;
	Header.ParamVec4Count   = Material.Layout.ParamVec4Count;
	Header.TextureRefOffset = static_cast<std::uint32_t>(Instance.GpuIndex)
		* KMaterialSsboTextureRefsPerInstance;
	Header.TextureRefCount  = Material.Layout.TextureParamCount;
	Header.ShadingBinId     = Instance.ShadingBinId;
	Header.ShadingModelType = static_cast<std::uint32_t>(Material.Asset.ShadingModel);
	Header.MaterialFlags    = Instance.MaterialFlags;
	Header.BoolBits         = Instance.BoolBits;
	Header.AlphaClipValue   = Material.Asset.AlphaClipValue;
	Header.OutlineWidthMeters = Material.Asset.Outline.WidthMeters;
	Header.LayoutVersion    = Material.Layout.ParamVec4Count;

	const std::uint32_t PackedOutline = (static_cast<std::uint32_t>(
		(std::min)((std::max)(Material.Asset.Outline.ColorLinear.X, 0.0f), 1.0f) * 255.0f + 0.5f))
		| (static_cast<std::uint32_t>(
			(std::min)((std::max)(Material.Asset.Outline.ColorLinear.Y, 0.0f), 1.0f) * 255.0f + 0.5f) << 8u)
		| (static_cast<std::uint32_t>(
			(std::min)((std::max)(Material.Asset.Outline.ColorLinear.Z, 0.0f), 1.0f) * 255.0f + 0.5f) << 16u)
		| (static_cast<std::uint32_t>(
			(std::min)((std::max)(Material.Asset.Outline.ColorLinear.W, 0.0f), 1.0f) * 255.0f + 0.5f) << 24u);
	Header.OutlineColorRgba8 = PackedOutline;

	ParamBuffer.WriteHeader(static_cast<std::uint32_t>(Instance.GpuIndex), Header);
	ParamBuffer.WriteParams(Header.ParamVec4Offset,
		std::span<const FVec4>(Instance.ParamValues.data(), Instance.ParamValues.size()));
	for (std::size_t TexIndex = 0; TexIndex < Instance.TextureValues.size(); ++TexIndex)
	{
		ParamBuffer.WriteTextureRef(Header.TextureRefOffset + static_cast<std::uint32_t>(TexIndex),
			Instance.TextureValues[TexIndex]);
	}
	ParamBuffer.WriteCustomData(static_cast<std::uint32_t>(Instance.GpuIndex),
		std::span<const FVec4>(Instance.CustomData.data(), Instance.CustomData.size()));
}

bool FMaterialModule::UpdateInstance(FMaterialInstanceHandle Handle,
	const FMaterialInstanceAsset& InstanceDesc)
{
	FInstanceRecord* Instance = FindInstance(Handle);
	if (Instance == nullptr)
	{
		return false;
	}
	const FMaterialRecord* Material = FindMaterial(Instance->Parent);
	if (Material == nullptr)
	{
		return false;
	}
	Instance->Asset = InstanceDesc;
	ResolveInstanceValues(*Instance, *Material);
	UploadInstance(*Instance, *Material);
	return true;
}

bool FMaterialModule::SetNumeric(FMaterialInstanceHandle Handle, std::string_view Name,
	const float* Components, std::uint32_t ComponentCount)
{
	FInstanceRecord* Instance = FindInstance(Handle);
	if (Instance == nullptr || Components == nullptr || ComponentCount == 0u)
	{
		return false;
	}
	const FMaterialParamSlot* Slot = Instance->Layout.FindSlot(Name);
	if (Slot == nullptr || Slot->IsTexture() || Slot->Type == EMaterialParamType::Bool)
	{
		return false;
	}
	const std::uint32_t Stored = Slot->GetComponentCount();
	if (Stored == 0u)
	{
		return false;
	}

	std::uint32_t Linear = (Slot->Vec4Offset * 4u) + Slot->ComponentOffset;
	for (std::uint32_t Component = 0; Component < Stored && Component < 4u; ++Component)
	{
		const std::uint32_t Row = Linear >> 2u;
		if (Row >= Instance->ParamValues.size())
		{
			return false;
		}
		float* Target = &Instance->ParamValues[Row].X;
		Target[Linear & 3u] = (Component < ComponentCount) ? Components[Component] : 0.0f;
		++Linear;
	}

	// Only the touched rows go to the GPU, and NOTHING recompiles: this is the zero-recompile path.
	if (Instance->GpuIndex >= 0)
	{
		// How many `vec4` rows this value spans (a straddling `vec3` may touch two).
		const std::uint32_t Rows = (Slot->ComponentOffset + Stored + 3u) / 4u;
		const std::uint32_t SafeRows = (Rows == 0u) ? 1u : Rows;
		const std::uint32_t BaseRow = Slot->Vec4Offset;
		if (BaseRow + SafeRows <= Instance->ParamValues.size())
		{
			ParamBuffer.WriteParams(BaseRow,
				std::span<const FVec4>(Instance->ParamValues.data() + BaseRow, SafeRows));
		}
	}
	return true;
}

bool FMaterialModule::SetInstanceScalar(FMaterialInstanceHandle Handle, std::string_view Name,
	float Value)
{
	return SetNumeric(Handle, Name, &Value, 1u);
}

bool FMaterialModule::SetInstanceVector(FMaterialInstanceHandle Handle, std::string_view Name,
	const FVec4& Value)
{
	const float Components[4] = { Value.X, Value.Y, Value.Z, Value.W };
	return SetNumeric(Handle, Name, Components, 4u);
}

bool FMaterialModule::SetInstanceInt(FMaterialInstanceHandle Handle, std::string_view Name,
	std::int32_t Value)
{
	FInstanceRecord* Instance = FindInstance(Handle);
	if (Instance == nullptr)
	{
		return false;
	}
	const FMaterialParamSlot* Slot = Instance->Layout.FindSlot(Name);
	if (Slot == nullptr || Slot->Type != EMaterialParamType::Int)
	{
		return false;
	}
	// Bit-exact: the shader reads it back with `floatBitsToInt`.
	const float Stored = std::bit_cast<float>(Value);
	return SetNumeric(Handle, Name, &Stored, 1u);
}

bool FMaterialModule::SetInstanceBool(FMaterialInstanceHandle Handle, std::string_view Name, bool Value)
{
	FInstanceRecord* Instance = FindInstance(Handle);
	if (Instance == nullptr)
	{
		return false;
	}
	const FMaterialParamSlot* Slot = Instance->Layout.FindSlot(Name);
	if (Slot == nullptr || Slot->BoolBitIndex == KMaterialInvalidSlot)
	{
		return false;
	}
	if (Value)
	{
		Instance->BoolBits |= (1u << Slot->BoolBitIndex);
	}
	else
	{
		Instance->BoolBits &= ~(1u << Slot->BoolBitIndex);
	}
	const FMaterialRecord* Material = FindMaterial(Instance->Parent);
	if (Material != nullptr)
	{
		UploadInstance(*Instance, *Material);
	}
	return true;
}

bool FMaterialModule::SetInstanceTexture(FMaterialInstanceHandle Handle, std::string_view Name,
	FMaterialTextureRef Ref)
{
	FInstanceRecord* Instance = FindInstance(Handle);
	if (Instance == nullptr)
	{
		return false;
	}
	const FMaterialParamSlot* Slot = Instance->Layout.FindSlot(Name);
	if (Slot == nullptr || Slot->TextureSlotIndex == KMaterialInvalidSlot)
	{
		return false;
	}
	Instance->TextureValues[Slot->TextureSlotIndex] = Ref.IsValid() ? Ref
		: FMaterialTextureRef::MakeDefault();
	// The texture reference lives in its own region, so only FOUR bytes travel this frame.
	ParamBuffer.WriteTextureRef(static_cast<std::uint32_t>(Instance->GpuIndex)
			* KMaterialSsboTextureRefsPerInstance + Slot->TextureSlotIndex,
		Instance->TextureValues[Slot->TextureSlotIndex]);
	return true;
}

bool FMaterialModule::SetInstanceCustomData(FMaterialInstanceHandle Handle, const FVec4& CustomData0,
	const FVec4& CustomData1, const FVec4& CustomData2, const FVec4& CustomData3)
{
	FInstanceRecord* Instance = FindInstance(Handle);
	if (Instance == nullptr)
	{
		return false;
	}
	Instance->CustomData.assign({ CustomData0, CustomData1, CustomData2, CustomData3 });
	if (Instance->GpuIndex >= 0)
	{
		ParamBuffer.WriteCustomData(static_cast<std::uint32_t>(Instance->GpuIndex),
			std::span<const FVec4>(Instance->CustomData.data(), Instance->CustomData.size()));
	}
	return true;
}

bool FMaterialModule::DestroyInstance(FMaterialInstanceHandle Handle)
{
	FInstanceRecord* Instance = FindInstance(Handle);
	if (Instance == nullptr)
	{
		return false;
	}
	if (Instance->GpuIndex >= 0)
	{
		ParamBuffer.ReleaseInstance(static_cast<std::uint32_t>(Instance->GpuIndex));
		Instance->GpuIndex = -1;
	}
	Instance->bLive = false;
	++Instance->Generation;
	return true;
}

bool FMaterialModule::GetInstanceParent(FMaterialInstanceHandle Handle,
	FMaterialHandle& OutParent) const
{
	const FInstanceRecord* Instance = FindInstance(Handle);
	if (Instance == nullptr)
	{
		return false;
	}
	OutParent = Instance->Parent;
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Analysis
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FMaterialModule::AnalyzeMaterial(const FMaterialAsset& Master,
	FMaterialStaticAnalysisResult& OutAnalysis, FMaterialParamLayout& OutLayout,
	FMaterialCompileDiagnostic& OutDiag) const
{
	OutAnalysis = FMaterialStaticAnalysisResult{};
	OutLayout   = FMaterialParamLayout{};
	OutDiag     = FMaterialCompileDiagnostic{};
	if (FallbackCompiler == nullptr)
	{
		// The analyzer is a cook-side pass. A runtime that has no provider cannot tell a hostile `.mmat`
		// from a legal one, so the honest answer is a refusal -- this method never invents a second,
		// weaker sandbox in the Runtime module.
		OutDiag.bSuccess = false;
		OutDiag.Section  = "Template";
		OutDiag.Message  = "no IMaterialFallbackCompiler is installed: the static analyzer is a "
			"cook-side pass this build does not provide";
		return false;
	}

	const std::vector<const FMaterialLayerAsset*> Resolved = ResolveLayers(Master);
	FMaterialHash128 ContentHash{};
	return FallbackCompiler->AnalyzeAndBuildLayout(Master, Resolved, OutAnalysis, OutLayout,
		ContentHash, &OutDiag);
}

bool FMaterialModule::CompileCheck(const FMaterialAsset& Master, EVertexFactoryType VFType,
	EMaterialPassType PassType, FMaterialCompileDiagnostic& OutDiag,
	std::string* OutGeneratedGlsl) const
{
	OutDiag = FMaterialCompileDiagnostic{};
	if (OutGeneratedGlsl != nullptr)
	{
		OutGeneratedGlsl->clear();
	}
	if (FallbackCompiler == nullptr)
	{
		OutDiag.bSuccess = false;
		OutDiag.Section  = "Template";
		OutDiag.Message  = "no IMaterialFallbackCompiler is installed: emitting GLSL is a cook-side "
			"pass this build does not provide";
		return false;
	}

	const std::vector<const FMaterialLayerAsset*> Resolved = ResolveLayers(Master);
	FMaterialStaticAnalysisResult Analysis{};
	FMaterialParamLayout          Layout{};
	FMaterialHash128              ContentHash{};
	if (!FallbackCompiler->AnalyzeAndBuildLayout(Master, Resolved, Analysis, Layout, ContentHash, &OutDiag))
	{
		return false;
	}

	const std::string DebugName = Master.Name + "_" + ToString(VFType) + "_" + ToString(PassType);
	const bool bBindless = (Rhi != nullptr) && Rhi->GetCapabilities().bBindless;

	FMaterialCompiledPass Emitted;
	if (!FallbackCompiler->EmitGlsl(Master, Analysis, Layout, VFType, PassType, bBindless, DebugName,
			Emitted, &OutDiag))
	{
		return false;
	}

	if (OutGeneratedGlsl != nullptr)
	{
		*OutGeneratedGlsl = Emitted.VertexSource + Emitted.FragmentSource + Emitted.ComputeSource;
	}
	OutDiag = FMaterialCompileDiagnostic{};
	OutDiag.bSuccess = true;
	return true;
}

bool FMaterialModule::MapCompilerDiagnostic(std::string_view RawCompilerLog,
	std::string_view ShaderName, FMaterialCompileDiagnostic& OutDiag) const
{
	OutDiag = FMaterialCompileDiagnostic{};
	if (FallbackCompiler == nullptr)
	{
		// The `#line` mapper is the emitter's mirror image and lives with it.
		OutDiag.bSuccess = false;
		OutDiag.Section  = "Template";
		OutDiag.Message  = "no IMaterialFallbackCompiler is installed: the `#line` diagnostic mapper is a "
			"cook-side pass this build does not provide";
		return false;
	}
	return FallbackCompiler->MapCompilerDiagnostic(RawCompilerLog, ShaderName, OutDiag);
}

bool FMaterialModule::GetMaterialParamLayout(FMaterialHandle Handle,
	FMaterialParamLayout& OutLayout) const
{
	const FMaterialRecord* Record = FindMaterial(Handle);
	if (Record == nullptr)
	{
		return false;
	}
	OutLayout = Record->Layout;
	return true;
}

bool FMaterialModule::GetMaterialAnalysis(FMaterialHandle Handle,
	FMaterialStaticAnalysisResult& OutAnalysis) const
{
	const FMaterialRecord* Record = FindMaterial(Handle);
	if (Record == nullptr)
	{
		return false;
	}
	OutAnalysis = Record->Analysis;
	return true;
}

FMaterialHash128 FMaterialModule::ComputeMaterialContentHash(const FMaterialAsset& Master) const
{
	if (FallbackCompiler == nullptr)
	{
		// An invalid (`{0,0}`) hash can never equal a real content hash, so a caller that compares it (the
		// `.mmat` / `.mcmat` hot-reload match) simply never matches -- the honest answer for "this process
		// cannot hash a source material".
		return FMaterialHash128{};
	}
	const std::vector<const FMaterialLayerAsset*> Resolved = ResolveLayers(Master);
	FMaterialStaticAnalysisResult Analysis{};
	FMaterialParamLayout          Layout{};
	FMaterialHash128              ContentHash{};
	if (!FallbackCompiler->AnalyzeAndBuildLayout(Master, Resolved, Analysis, Layout, ContentHash, nullptr))
	{
		return FMaterialHash128{};
	}
	return ContentHash;
}

FMaterialShaderLayout FMaterialModule::ComputeShaderLayout(const FMaterialAsset& Master) const
{
	if (FallbackCompiler == nullptr)
	{
		return FMaterialShaderLayout{};
	}
	const std::vector<const FMaterialLayerAsset*> Resolved = ResolveLayers(Master);
	FMaterialStaticAnalysisResult Analysis{};
	FMaterialParamLayout          Layout{};
	FMaterialHash128              ContentHash{};
	if (!FallbackCompiler->AnalyzeAndBuildLayout(Master, Resolved, Analysis, Layout, ContentHash, nullptr))
	{
		return FMaterialShaderLayout{};
	}
	// The ENUMERATION itself is Runtime header code (`EnumerateMaterialShaderLayout` in
	// `MaterialShaderABI.h`), i.e. the same pruning matrix the renderer uses: only the analysis needed the
	// compiler.
	return EnumerateMaterialShaderLayout(Master, Analysis, ContentHash);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Runtime / compilation
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FMaterialModule::ApplyShaderCacheDirectory(IShaderProgramLibrary& ShaderLib)
{
	if (bDdcDirectoryApplied || Config.DdcVirtualDirectory.empty())
	{
		return;
	}
	// The disk layer is the FALLBACK provider's. Until a provider has registered itself,
	// `SetFallbackCacheDirectory` is a deliberate no-op, so "the call returned" is not "the setting took".
	// `HasFallbackCompiler()` is the observable that separates the two, and it is exactly what makes this
	// method safe to retry from the first compile of every permutation.
	if (!ShaderLib.HasFallbackCompiler())
	{
		return;
	}
	ShaderLib.SetFallbackCacheDirectory(Config.DdcVirtualDirectory);
	bDdcDirectoryApplied = true;
}

bool FMaterialModule::CompileOneJob(MaterialDetail::FMaterialShaderJob& Job)
{
	const FMaterialRecord* Record = FindMaterialByHash(Job.Key.IRHash);
	if (Record == nullptr)
	{
		Job.Diagnostic.bSuccess = false;
		Job.Diagnostic.Section  = "Template";
		Job.Diagnostic.Message  = "the job's material is no longer registered";
		return false;
	}
	if (Record->bCooked)
	{
		// A cooked record is READY by construction (`RegisterCookedMaterial` validated every key). Reaching
		// here would mean the job was invalidated, and a shipped process has nothing to recompile from: the
		// material's source is not in the file.
		Job.Diagnostic.bSuccess = false;
		Job.Diagnostic.Section  = "Template";
		Job.Diagnostic.Message  = "a COOKED material cannot be recompiled: re-register its `.mcmat`";
		return false;
	}
	if (FallbackCompiler == nullptr)
	{
		Job.Diagnostic.bSuccess = false;
		Job.Diagnostic.Section  = "Template";
		Job.Diagnostic.Message  = "no IMaterialFallbackCompiler is installed: this process cannot compile a "
			"source material (it loads cooked `.mcmat` records)";
		return false;
	}

	// The stage is emitted and compiled by the provider, which owns the ShaderDDC it writes through. This
	// module owns no shader compiler, no emitter and no cache: it only files the resulting keys and words
	// into the job.
	IShaderProgramLibrary* const ShaderLib = GetShaderProgramLibrary();
	if (ShaderLib != nullptr)
	{
		ApplyShaderCacheDirectory(*ShaderLib);
	}

	// The SPIR-V target is a property of the DEVICE, never of the source text: a process with no device
	// refuses (uploading a module built for another target is worse than not drawing).
	EShaderPlatformType Platform{};
	if (!GetDeviceShaderPlatform(Platform))
	{
		Job.Diagnostic.bSuccess = false;
		Job.Diagnostic.Section  = "Template";
		Job.Diagnostic.Message  = "cannot compile a material stage without a device: no RHI service is "
			"installed";
		return false;
	}

	FMaterialCompiledPass Compiled;
	if (!FallbackCompiler->EmitAndCompilePass(Record->Asset, Record->Analysis, Record->Layout,
			Job.VertexFactoryType, Job.PassType, Job.bBindless, Platform, Job.DebugName, Compiled,
			&Job.Diagnostic))
	{
		return false;
	}

	Job.VertexSpirv   = std::move(Compiled.VertexSpirv);
	Job.FragmentSpirv = std::move(Compiled.FragmentSpirv);
	Job.ComputeSpirv  = std::move(Compiled.ComputeSpirv);
	return true;
}

void FMaterialModule::PumpAsyncCompilations(std::size_t FrameSlot)
{
	(void)FrameSlot;
	if (!bInitialized)
	{
		return;
	}
	// Bounded per call: a frame never stalls on more than `MaxCompilesPerPump` permutations. When the host
	// supplies a task system the SAME body would be dispatched on it (never a private thread pool); with no
	// task system this is the safe synchronous fallback.
	const std::uint32_t Limit = Config.MaxCompilesPerPump;
	(void)ShaderMaps.Pump([this](MaterialDetail::FMaterialShaderJob& Job) { return CompileOneJob(Job); },
		Limit);
}

void FMaterialModule::FlushDirtyParameters(std::size_t FrameSlot)
{
	if (!bInitialized || FramesInFlight == 0u)
	{
		return;
	}
	// `FramesInFlight` is the device's K and is non-zero once initialized; a call made before that has no
	// ring to flush and returns above instead of flushing into slot 0.
	const std::size_t Slot = FrameSlot % FramesInFlight;
	const std::uint32_t Ranges = ParamBuffer.FlushDirty(bGpuReady ? Rhi : nullptr, Slot);
	FlushCount += Ranges;
}

bool FMaterialModule::EnsureFallbackShaders()
{
	if (bFallbackShadersReady)
	{
		return true;
	}
	// The two proxy stages are ACQUIRED BY ID, exactly like a built-in program: the catalog entry (a DEV
	// build) or the baked `ShaderLibrary.bin` (a SHIPPED build) answers, and this module contains no GLSL
	// for them. `AcquireProgramForDevice` derives the SPIR-V target from the DEVICE and refuses (with a
	// diagnostic) in a process that has none -- which is the same truth `GetFallbackPipeline` depends on.
	IShaderProgramLibrary* const ShaderLib = GetShaderProgramLibrary();
	if (ShaderLib == nullptr)
	{
		return false;
	}
	ApplyShaderCacheDirectory(*ShaderLib);

	std::string VertexDiagnostic;
	if (!ShaderLib->AcquireProgramForDevice(FProgramId::FromLiteral(KFallbackVertexProgramId),
			EShaderStageType::Vertex, {}, FallbackVertexSpirv, nullptr, &VertexDiagnostic))
	{
		MAHO_LOG_ERROR("Material", "the fallback vertex program '{}' could not be acquired: {}",
			KFallbackVertexProgramId, VertexDiagnostic);
		return false;
	}
	std::string FragmentDiagnostic;
	if (!ShaderLib->AcquireProgramForDevice(FProgramId::FromLiteral(KFallbackFragmentProgramId),
			EShaderStageType::Fragment, {}, FallbackFragmentSpirv, nullptr, &FragmentDiagnostic))
	{
		MAHO_LOG_ERROR("Material", "the fallback fragment program '{}' could not be acquired: {}",
			KFallbackFragmentProgramId, FragmentDiagnostic);
		return false;
	}
	bFallbackShadersReady = true;
	return true;
}

FRHIPipelineHandle FMaterialModule::GetFallbackPipeline(const FMaterialPipelineTargetDesc& Target)
{
	if (Rhi == nullptr || !EnsureFallbackShaders())
	{
		return {};
	}
	const std::uint64_t SubKey = MakePipelineSubKey(Target, 0x46414C4Cu /* "FALL" */);
	if (const FRHIPipelineHandle Cached = ShaderMaps.FindFallbackPipeline(SubKey); Cached.IsValid())
	{
		return Cached;
	}

	const FRHIVertexBinding Binding{ 0u, KMaterialVertexStride, false };
	// The FALLBACK vertex shader reads position and UV0 only (it is a checkerboard proxy, not a lit
	// surface). Declaring the other three locations anyway makes the Validation Layer warn that they are
	// "not consumed", so the fallback pipeline declares exactly the two it consumes -- the same principle
	// as the real pipelines, whose shader reads all five.
	const FRHIVertexAttribute Attributes[2] = {
		{ KMaterialVertexAttributes[0].Location, 0u, KMaterialVertexAttributes[0].Format,
			KMaterialVertexAttributes[0].Offset },
		{ KMaterialVertexAttributes[2].Location, 0u, KMaterialVertexAttributes[2].Format,
			KMaterialVertexAttributes[2].Offset },
	};

	FRHIGraphicsPipelineDesc Desc{};
	Desc.VertexSpirv                = FallbackVertexSpirv;
	Desc.FragmentSpirv              = FallbackFragmentSpirv;
	Desc.VertexBindings             = std::span<const FRHIVertexBinding>(&Binding, 1u);
	Desc.VertexAttributes           = std::span<const FRHIVertexAttribute>(Attributes, 2u);
	Desc.ColorFormat                = Target.ColorFormat;
	// Gap #1 / 1.3: the same multi-target tail the real pipelines get, so a capture pass that falls back to
	// the proxy still presents the attachment shape its frame graph bound.
	Desc.ExtraColorFormats          = ExtraAttachmentSpan(Target);
	Desc.DepthFormat                = Target.DepthFormat;
	Desc.PushConstantBytes          = KMaterialPushConstantBytes;
	Desc.UniformBindingCount        = 1u;
	Desc.SampledTextureBindingCount = 0u;
	// The fallback declares the SAME single SSBO slot the material pipelines do, so a consumer that binds
	// UBO 0 + SSBO 12 for every draw never hands a pipeline a descriptor layout it does not declare.
	Desc.StorageBufferBindingCount  = 1u;
	Desc.BlendMode                  = Target.BlendMode;
	Desc.bDepthTest                 = Target.bDepthTest;
	Desc.bDepthWrite                = Target.bDepthWrite;
	Desc.DepthCompareOp             = ERHICompareOp::Greater;
	Desc.CullMode                   = Target.CullMode;
	Desc.FrontFace                  = Target.FrontFace;
	Desc.bUseBindlessSet1           = false;
	Desc.DebugName                  = "MahoMaterialFallback";

	const FRHIPipelineHandle Handle = Rhi->CreateGraphicsPipeline(Desc);
	if (Handle.IsValid())
	{
		ShaderMaps.StoreFallbackPipeline(SubKey, Handle);
	}
	return Handle;
}

void FMaterialModule::GetSet0BindingCounts(FMaterialInstanceHandle Instance, EVertexFactoryType VFType,
	EMaterialPassType PassType, std::uint32_t& OutUniformBindings, std::uint32_t& OutSampledBindings,
	std::uint32_t& OutStorageBindings) const
{
	(void)Instance;
	(void)VFType;
	// ONE rule, shared with the cook (`ResolveMaterialSet0BindingCounts`): a seeded `.mcmat` records the
	// same numbers this call answers, so a consumer that declares its descriptors from this method and a
	// pipeline created from the record can never disagree about the Set 0 shape.
	const FMaterialSet0BindingCounts Counts =
		ResolveMaterialSet0BindingCounts(PassType, (Rhi != nullptr) && Rhi->GetCapabilities().bBindless);
	OutUniformBindings = Counts.UniformBindings;
	OutSampledBindings = Counts.SampledBindings;
	OutStorageBindings = Counts.StorageBindings;
}

FRHIPipelineHandle FMaterialModule::GetOrFallbackGraphicsPipeline(FMaterialInstanceHandle InstanceHandle,
	EVertexFactoryType VFType, EMaterialPassType PassType,
	const FMaterialPipelineTargetDesc& TargetDesc)
{
	if (Rhi == nullptr)
	{
		return {};
	}
	const FInstanceRecord* Instance = FindInstance(InstanceHandle);
	if (Instance == nullptr)
	{
		return GetFallbackPipeline(TargetDesc);
	}
	const FMaterialRecord* Record = FindMaterial(Instance->Parent);
	if (Record == nullptr)
	{
		return GetFallbackPipeline(TargetDesc);
	}
	if (!ShouldCompileMaterialPermutation(Record->Asset, Record->Analysis, VFType, PassType))
	{
		return {};
	}

	// ── A COOKED record decides its own Set 0 shape; a source one asks the device ────────────────────
	//
	// The difference is not cosmetic: the run-time `bBindless` is a CAPABILITY of this device, while a
	// `.mcmat` section's modules were compiled against the table shape the COOK chose. Reading the live
	// capability for a cooked pass would present a bindless module with a Set 0 descriptor set on a
	// machine that reports no bindless support (or the reverse).
	const FMaterialCookedPassProgram* CookedPass =
		Record->bCooked ? Record->FindCookedPass(VFType, PassType) : nullptr;
	if (Record->bCooked && CookedPass == nullptr)
	{
		// The cook did not bake this permutation for this platform: a proxy keeps the frame legal, and the
		// log names the pair so an operator sees a cook gap instead of a mysterious checkerboard.
		MAHO_LOG_ERROR("Material", "the cooked material '{}' has no ({}, {}) permutation for this platform: "
			"re-cook it", Record->Asset.Name, ToString(VFType), ToString(PassType));
		return GetFallbackPipeline(TargetDesc);
	}
	const bool bBindless = Record->bCooked ? CookedPass->bBindless
	                                       : Rhi->GetCapabilities().bBindless;

	const FMaterialShaderKey Key = MakeShaderKeyFor(*Record, VFType, PassType, bBindless);
	const std::string DebugName = Record->Asset.Name + "_" + ToString(VFType) + "_" + ToString(PassType);
	const std::size_t JobIndex = ShaderMaps.Register(Key, VFType, PassType, bBindless, DebugName);
	MaterialDetail::FMaterialShaderJob* Job = ShaderMaps.FindJob(JobIndex);
	if (Job == nullptr || Job->State != MaterialDetail::EMaterialShaderJobStateType::Ready)
	{
		// Still compiling (or failed): the checkerboard proxy keeps the frame legal and visible.
		return GetFallbackPipeline(TargetDesc);
	}

	const std::uint64_t SubKey = MakePipelineSubKey(TargetDesc, Key.RenderStateHash);
	if (const FRHIPipelineHandle Cached = ShaderMaps.FindGraphicsPipeline(JobIndex, SubKey);
		Cached.IsValid())
	{
		return Cached;
	}

	const FRHIVertexBinding Binding{ 0u, KMaterialVertexStride, false };
	const FRHIVertexAttribute Attributes[5] = {
		{ KMaterialVertexAttributes[0].Location, 0u, KMaterialVertexAttributes[0].Format,
			KMaterialVertexAttributes[0].Offset },
		{ KMaterialVertexAttributes[1].Location, 0u, KMaterialVertexAttributes[1].Format,
			KMaterialVertexAttributes[1].Offset },
		{ KMaterialVertexAttributes[2].Location, 0u, KMaterialVertexAttributes[2].Format,
			KMaterialVertexAttributes[2].Offset },
		{ KMaterialVertexAttributes[3].Location, 0u, KMaterialVertexAttributes[3].Format,
			KMaterialVertexAttributes[3].Offset },
		{ KMaterialVertexAttributes[4].Location, 0u, KMaterialVertexAttributes[4].Format,
			KMaterialVertexAttributes[4].Offset },
	};

	const FMaterialSet0BindingCounts Counts = Record->bCooked
		? FMaterialSet0BindingCounts{ CookedPass->UniformBindings, CookedPass->SampledBindings,
			CookedPass->StorageBindings }
		: ResolveMaterialSet0BindingCounts(PassType, bBindless);

	FRHIGraphicsPipelineDesc Desc{};
	Desc.VertexSpirv     = Job->VertexSpirv;
	Desc.FragmentSpirv   = Job->FragmentSpirv;
	Desc.VertexBindings  = std::span<const FRHIVertexBinding>(&Binding, 1u);
	Desc.VertexAttributes = std::span<const FRHIVertexAttribute>(Attributes, 5u);
	Desc.ColorFormat     = TargetDesc.ColorFormat;
	// Gap #1 / 1.3: the optional MULTI-TARGET tail reaches the real pipeline too, so a gbuffer permutation
	// that writes four attachments gets a four-target `VkPipeline`. A single-target caller keeps an empty span
	// (its `ColorAttachmentCount` is 1) and therefore the exact pipeline it had before.
	Desc.ExtraColorFormats = ExtraAttachmentSpan(TargetDesc);
	Desc.DepthFormat     = TargetDesc.DepthFormat;
	Desc.PushConstantBytes = KMaterialPushConstantBytes;
	Desc.UniformBindingCount = Counts.UniformBindings;
	Desc.SampledTextureBindingCount = Counts.SampledBindings;
	Desc.StorageBufferBindingCount  = Counts.StorageBindings;
	Desc.StorageImageBindingCount   = 0u;
	Desc.BlendMode       = TargetDesc.BlendMode;
	Desc.bDepthTest      = TargetDesc.bDepthTest;
	Desc.bDepthWrite     = TargetDesc.bDepthWrite;
	Desc.DepthCompareOp  = ERHICompareOp::Greater; // Reverse-Z
	Desc.CullMode        = TargetDesc.CullMode;
	Desc.FrontFace       = TargetDesc.FrontFace;
	Desc.bUseBindlessSet1 = bBindless;
	Desc.DebugName       = DebugName;

	const FRHIPipelineHandle Handle = Rhi->CreateGraphicsPipeline(Desc);
	if (!Handle.IsValid())
	{
		return GetFallbackPipeline(TargetDesc);
	}
	ShaderMaps.StoreGraphicsPipeline(JobIndex, SubKey, Handle);
	return Handle;
}

FRHIComputePipelineHandle FMaterialModule::GetOrFallbackShadingComputePipeline(
	FMaterialInstanceHandle InstanceHandle, EVertexFactoryType VFType)
{
	if (Rhi == nullptr)
	{
		return {};
	}
	const FInstanceRecord* Instance = FindInstance(InstanceHandle);
	if (Instance == nullptr)
	{
		return {};
	}
	const FMaterialRecord* Record = FindMaterial(Instance->Parent);
	if (Record == nullptr)
	{
		return {};
	}
	if (!ShouldCompileMaterialPermutation(Record->Asset, Record->Analysis, VFType,
			EMaterialPassType::MaterialShading))
	{
		return {};
	}

	const FMaterialCookedPassProgram* CookedPass = Record->bCooked
		? Record->FindCookedPass(VFType, EMaterialPassType::MaterialShading)
		: nullptr;
	if (Record->bCooked && CookedPass == nullptr)
	{
		return {};
	}
	const bool bBindless = Record->bCooked ? CookedPass->bBindless
	                                       : Rhi->GetCapabilities().bBindless;

	const FMaterialShaderKey Key = MakeShaderKeyFor(*Record, VFType, EMaterialPassType::MaterialShading,
		bBindless);
	const std::string DebugName = Record->Asset.Name + "_" + ToString(VFType) + "_MaterialShading";
	const std::size_t JobIndex = ShaderMaps.Register(Key, VFType, EMaterialPassType::MaterialShading,
		bBindless, DebugName);
	MaterialDetail::FMaterialShaderJob* Job = ShaderMaps.FindJob(JobIndex);
	if (Job == nullptr || Job->State != MaterialDetail::EMaterialShaderJobStateType::Ready)
	{
		return {};
	}

	const std::uint64_t SubKey = static_cast<std::uint64_t>(Key.RenderStateHash);
	if (const FRHIComputePipelineHandle Cached = ShaderMaps.FindComputePipeline(JobIndex, SubKey);
		Cached.IsValid())
	{
		return Cached;
	}

	const FMaterialSet0BindingCounts Counts = Record->bCooked
		? FMaterialSet0BindingCounts{ CookedPass->UniformBindings, CookedPass->SampledBindings,
			CookedPass->StorageBindings }
		: ResolveMaterialSet0BindingCounts(EMaterialPassType::MaterialShading, bBindless);

	FRHIComputePipelineDesc Desc{};
	Desc.ComputeSpirv              = Job->ComputeSpirv;
	Desc.PushConstantBytes         = KMaterialPushConstantBytes;
	Desc.UniformBindingCount       = Counts.UniformBindings;
	Desc.SampledTextureBindingCount = Counts.SampledBindings; // uSceneDepth at binding 8 (slot 4)
	Desc.StorageBufferBindingCount = Counts.StorageBindings;
	Desc.StorageImageBindingCount  = 1u;
	Desc.bUseBindlessSet1          = bBindless;
	Desc.DebugName                 = DebugName;

	const FRHIComputePipelineHandle Handle = Rhi->CreateComputePipeline(Desc);
	if (Handle.IsValid())
	{
		ShaderMaps.StoreComputePipeline(JobIndex, SubKey, Handle);
	}
	return Handle;
}

FRHIBufferHandle FMaterialModule::GetMaterialParamSSBO(std::size_t FrameSlot) const noexcept
{
	// No ring yet (before `Initialize`) means no buffer: `{}`, never ring position 0 of another frame.
	if (FramesInFlight == 0u)
	{
		return {};
	}
	return ParamBuffer.GetBuffer(FrameSlot % FramesInFlight);
}

FMaterialGlobalConstants FMaterialModule::GetGlobalConstants() const noexcept
{
	// The very same map the CPU writer used, so UBO 0's `Globals` can never drift from the ring.
	return ParamBuffer.MakeGlobalConstants();
}

std::uint32_t FMaterialModule::GetShadingBinId(FMaterialInstanceHandle Handle) const noexcept
{
	const FInstanceRecord* Instance = FindInstance(Handle);
	return (Instance != nullptr) ? Instance->ShadingBinId : 0u;
}

std::uint32_t FMaterialModule::GetInstanceIndex(FMaterialInstanceHandle Handle) const noexcept
{
	const FInstanceRecord* Instance = FindInstance(Handle);
	return (Instance != nullptr && Instance->GpuIndex >= 0)
		? static_cast<std::uint32_t>(Instance->GpuIndex)
		: 0xFFFFFFFFu;
}

FMaterialServiceStats FMaterialModule::GetStats() const noexcept
{
	FMaterialServiceStats Stats;
	for (const FMaterialRecord& Record : Materials)
	{
		Stats.MaterialCount += Record.bLive ? 1u : 0u;
	}
	for (const FLayerRecord& Record : Layers)
	{
		Stats.LayerCount += Record.bLive ? 1u : 0u;
	}
	for (const FInstanceRecord& Record : Instances)
	{
		Stats.InstanceCount += Record.bLive ? 1u : 0u;
	}
	Stats.MaxInstances       = Config.MaxInstances;
	Stats.ShaderCompileCount = ShaderMaps.GetCompileAttempts();
	Stats.ShaderCacheHits    = ShaderMaps.GetPipelineCacheHits();
	// F3-F7 / M1: the DDC numbers ARE the unified `ShaderDDC`'s numbers. There is one cache in the process
	// and `Material` is only a producer, so "the material's hit count" and "the shader cache's hit count"
	// are the same measurement -- fabricating a private tally here would be a second source of truth.
	//
	//   DdcHits       = memory + disk hits (a hit is a hit: zero `shaderc` work either way)
	//   DdcMisses     = ACTUAL compiles, i.e. requests that fell all the way through to the compiler.
	//                   Deliberately NOT `MemoryMisses`: a DISK hit is a memory miss too, and a caller
	//                   that grades "the second run recompiled nothing" must see that number stay flat.
	//   DdcDiskWrites = `.mspirv` blobs written (the cold-start half of the same proof)
	const IShaderProgramLibrary* const ShaderLib = GetShaderProgramLibrary();
	const FShaderCompilerCacheStats Cache = (ShaderLib != nullptr)
		? ShaderLib->GetFallbackCacheStats()
		: FShaderCompilerCacheStats{};
	Stats.DdcHits       = static_cast<std::uint32_t>(Cache.MemoryHits + Cache.DiskHits);
	Stats.DdcMisses     = static_cast<std::uint32_t>(Cache.Compiles);
	Stats.DdcDiskWrites = static_cast<std::uint32_t>(Cache.DiskWrites);
	Stats.PipelineCount = static_cast<std::uint32_t>(ShaderMaps.GetGraphicsPipelineCount()
		+ ShaderMaps.GetComputePipelineCount());
	Stats.PendingCompiles   = ShaderMaps.CountPending();
	Stats.ParamBufferBytes  = ParamBuffer.GetBufferBytes();
	Stats.DirtyFlushCount   = FlushCount;
	Stats.bGpuReady         = bGpuReady;
	return Stats;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Defaults / codecs / self test
// ══════════════════════════════════════════════════════════════════════════════════════════════════

FRHITextureHandle FMaterialModule::GetDefaultWhiteTexture() const noexcept
{
	return ParamBuffer.GetDefaultTexture(0u);
}

FRHITextureHandle FMaterialModule::GetDefaultBlackTexture() const noexcept
{
	return ParamBuffer.GetDefaultTexture(1u);
}

FRHITextureHandle FMaterialModule::GetDefaultNormalTexture() const noexcept
{
	return ParamBuffer.GetDefaultTexture(2u);
}

FRHITextureHandle FMaterialModule::GetDefaultOrmTexture() const noexcept
{
	return ParamBuffer.GetDefaultTexture(3u);
}

FMaterialTextureRef FMaterialModule::GetDefaultTextureRef(
	EMaterialTextureSourceType SourceType) const noexcept
{
	// The reserved defaults carry their REAL bindless slots (captured at `Initialize`), so a ref handed to a
	// consumer samples the actual 1x1 texel rather than "whatever slot 0 happened to be".
	const std::uint32_t Slot = DefaultRefs[0].IsValid() ? DefaultRefs[0].GetSlot()
	                                                    : FMaterialTextureRef::KDefaultWhiteSlot;
	return FMaterialTextureRef::Pack(Slot, SourceType, static_cast<std::uint8_t>(
		ERHISamplerType::LinearRepeat), false, false, false);
}

bool FMaterialModule::SerializeMaterialAsset(const FMaterialAsset& Asset, EMaterialCodecFormat Format,
	std::vector<std::byte>& OutBytes) const
{
	EnsureReflection();
	return MaterialDetail::SerializeMaterial(GetArchiveService(), Asset, Format, OutBytes);
}

bool FMaterialModule::DeserializeMaterialAsset(FMaterialAsset& OutAsset, EMaterialCodecFormat Format,
	std::span<const std::byte> Bytes) const
{
	EnsureReflection();
	return MaterialDetail::DeserializeMaterial(GetArchiveService(), OutAsset, Format, Bytes);
}

bool FMaterialModule::SerializeLayerAsset(const FMaterialLayerAsset& Asset, EMaterialCodecFormat Format,
	std::vector<std::byte>& OutBytes) const
{
	EnsureReflection();
	return MaterialDetail::SerializeLayer(GetArchiveService(), Asset, Format, OutBytes);
}

bool FMaterialModule::DeserializeLayerAsset(FMaterialLayerAsset& OutAsset, EMaterialCodecFormat Format,
	std::span<const std::byte> Bytes) const
{
	EnsureReflection();
	return MaterialDetail::DeserializeLayer(GetArchiveService(), OutAsset, Format, Bytes);
}

bool FMaterialModule::SerializeInstanceAsset(const FMaterialInstanceAsset& Asset,
	EMaterialCodecFormat Format, std::vector<std::byte>& OutBytes) const
{
	EnsureReflection();
	return MaterialDetail::SerializeInstance(GetArchiveService(), Asset, Format, OutBytes);
}

bool FMaterialModule::DeserializeInstanceAsset(FMaterialInstanceAsset& OutAsset,
	EMaterialCodecFormat Format, std::span<const std::byte> Bytes) const
{
	EnsureReflection();
	return MaterialDetail::DeserializeInstance(GetArchiveService(), OutAsset, Format, Bytes);
}

std::uint64_t FMaterialModule::GetDdcHitCount() const noexcept
{
	const IShaderProgramLibrary* const ShaderLib = GetShaderProgramLibrary();
	if (ShaderLib == nullptr)
	{
		return 0u;
	}
	const FShaderCompilerCacheStats Cache = ShaderLib->GetFallbackCacheStats();
	return Cache.MemoryHits + Cache.DiskHits;
}

std::uint64_t FMaterialModule::GetDdcMissCount() const noexcept
{
	// A MISS is a compile: the requests the material handed to the shader cache and that ended in
	// `shaderc` rather than in the memory LRU or a `/Saved/.../<hex>.mspirv` blob.
	const IShaderProgramLibrary* const ShaderLib = GetShaderProgramLibrary();
	return (ShaderLib != nullptr) ? ShaderLib->GetFallbackCacheStats().Compiles : 0u;
}

std::size_t FMaterialModule::ClearDdcMemoryCache()
{
	// The disk blobs are untouched: the next `PumpAsyncCompilations` re-asks the SAME library, misses the
	// (now empty) memory LRU, reads the blob back from `Config.DdcVirtualDirectory` and counts a HIT --
	// which is the proof that a real process restart needs zero `shaderc` work.
	IShaderProgramLibrary* const ShaderLib = GetShaderProgramLibrary();
	if (ShaderLib == nullptr)
	{
		return 0u;
	}
	// Report what was actually dropped, read BEFORE clearing: `0` is an honest answer ("the cache was
	// already cold"), and a positive number proves the memory layer really held the material's stages.
	const std::size_t Before = static_cast<std::size_t>(ShaderLib->GetFallbackCacheStats().EntryCount);
	ShaderLib->ClearFallbackCacheMemory();
	return Before;
}

bool FMaterialModule::RunCpuMathReferenceSelfTest(std::string& OutReport,
	std::uint32_t& OutFailures) const
{
	OutFailures = 0u;
	if (FallbackCompiler == nullptr)
	{
		// The battery moved with the emitter: it grades the constants the emitted GLSL bakes in, so it can
		// only live where the emitter does. The header-only `EvaluateMaterial*` functions in `IMaterial.h`
		// stay available in every process, which is what a Runtime-only sanity check should use.
		OutReport += "SKIP: no IMaterialFallbackCompiler is installed -- the CPU math oracle is a "
			"cook-side pass this build does not provide\n";
		return false;
	}
	return FallbackCompiler->RunCpuMathSelfTest(OutReport, OutFailures);
}

} // namespace Maho::Material

// `ShaderProgram` (Runtime) must be installed before `Initialize`: `Material` reaches the shader cache and
// the baked `ShaderLibrary.bin` through `Maho::GetShaderProgramLibrary()` (the two fallback stages are
// acquired BY ID from that library). Runtime -> Runtime, so the edge is legal and adds no `.lib`.
//
// NOTHING ELSE IS NAMED HERE, and that is the point:
//   - `Render` is gone (the PSOs are `IRHI::CreateGraphicsPipeline` / `CreateComputePipeline`);
//   - no compiler module is named at all -- the fallback stages are precompiled, and the
//     `IMaterialFallbackCompiler` ABI in `IMaterial.h` is a hook nothing in this tree registers. That is
//     what lets a Shipping build load `Material.dll` in a process with no shader compiler anywhere.
static constexpr const char* KMaterialDependencies[] = { "ShaderProgram", nullptr };

MAHO_IMPLEMENT_MODULE(Maho::Material::FMaterialModule, "Material", KMaterialDependencies)
