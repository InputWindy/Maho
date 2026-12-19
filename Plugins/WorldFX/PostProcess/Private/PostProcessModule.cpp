/// @file
/// @brief Anonymous `PostProcess.dll`: the 5-level Jimenez Bloom, the GPU 64-bin histogram auto
///        exposure, the AgX / ACES / Reinhard tone mappers, the fantasy Lift/Gamma/Gain grade, the IGN
///        dither and FXAA 3.11 Quality.
///
/// Structure (why it is shaped this way):
///   - **The CPU half installs with NO device.** `EvaluateAgxCpu`, `EvaluateAcesCpu`,
///     `EvaluateBloomSoftKneeCpu`, `ComputeLogLuminanceBinCpu`, `ComputeAverageLogLuminanceCpu` and
///     `ComputeExposureFromHistogramCpu` are pure value math, so a cook / server / headless process
///     installs this DLL and grades the whole colour pipeline with no `IRHI` at all.
///   - **The GPU chain is explicit recording, not a hidden frame hook.** `RecordPostProcess` records
///     into the CALLER's command list. The `PostProcess`-stage feature (`PostProcess.Chain`) is a thin
///     adapter over the SAME record function, so the frame-graph path and the explicit path cannot
///     drift -- which is exactly the `Atmosphere.ApplyFog` contract.
///   - **Nothing on this path ever blocks.** The parameter ring is `CpuToGpu` (a `memcpy`), the Bloom
///     pyramid and the two buffers are written by compute dispatches, and the exposure is read by the
///     tone-map draw in the SAME command list. The two blocking uploads in the whole module are the
///     zeroed histogram and the 1x1 black fallback, both at `Initialize`.
///   - **Zero leaked GPU handles.** Every texture and buffer is created in `Initialize` /
///     `EnsureGpuResources` and destroyed in `ReleaseGpuResources` (idempotent, callable from either the
///     feature's teardown or `Shutdown`). The pipelines come out of the RENDERER's PSO cache, so they are
///     cleared here and released there.
#include <Render/FrameUpload.h>
#include "PostProcessMath.h"
// Kept included although no builder is called any more: this header owns the seventeen `FShaderProgramDesc`s and
// the BUILD-time gates that pin the shader BYTES the offline packer bakes (marker counts, the single
// `#version` per program, the block-count and block-identity of every stage). Dropping the include would
// silence every one of those `static_assert`s without anyone noticing; the stages themselves are acquired as
// precompiled SPIR-V by id below.
#include "PostProcessShaders.h"

#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <PostProcess/IPostProcess.h>
#include <Render/IRender.h>
#include <Shader/IShaderProgramLibrary.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <vector>

namespace
{

/// @brief How many `CpuToGpu` parameter slots the uniform ring owns.
///
/// A ring (not one buffer) because a frame in flight still reads the bytes it was handed: the GPU sees
/// the block at submit time, so a shallow ring would let the next frame's `memcpy` rewrite a block the
/// previous frame is still consuming.
constexpr std::size_t KPostProcessParamSlots = 8;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The program ids -- this plugin's half of the offline shader contract
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// Every stage this plugin dispatches is a PRECOMPILED SPIR-V module in `ShaderLibrary.bin`, baked offline by
// `cmake/MahoOfflineShaderPack.py`; this translation unit holds no GLSL text and contains no `#version` line
// at all. The literal inside each `FromLiteral` is EXACTLY the id that packer files the module under (the
// `"PostProcess.*"` entries of its `build_program_list`), so the table below IS the contract between the two:
// an id that drifts is refused at acquisition -- with a diagnostic naming the stage -- instead of silently
// fetching a different kernel.
//
// `AcquireProgramForDevice` derives the SPIR-V target from the installed device, so this one table serves
// both the Vulkan 1.1 (Mobile) and the Vulkan 1.2 (Desktop / HighEnd) section of the library.

/// @brief `PostProcess.BloomPrefilter`: soft-knee threshold + the first 1/2 downsample (compute).
constexpr Maho::FProgramId KBloomPrefilterProgram =
	Maho::FProgramId::FromLiteral("PostProcess.BloomPrefilter");

/// @brief `PostProcess.BloomDownsample`: the 13-tap Jimenez downsample (compute).
constexpr Maho::FProgramId KBloomDownsampleProgram =
	Maho::FProgramId::FromLiteral("PostProcess.BloomDownsample");

/// @brief `PostProcess.BloomUpsample`: the 9-tap tent upsample, accumulated into the finer level (compute).
constexpr Maho::FProgramId KBloomUpsampleProgram =
	Maho::FProgramId::FromLiteral("PostProcess.BloomUpsample");

/// @brief `PostProcess.Histogram`: the 64-bin log-luminance histogram build (compute).
constexpr Maho::FProgramId KHistogramProgram = Maho::FProgramId::FromLiteral("PostProcess.Histogram");

/// @brief `PostProcess.ExposureAdapt`: histogram reduction + the eye-adaptation exponential (compute).
constexpr Maho::FProgramId KExposureAdaptProgram =
	Maho::FProgramId::FromLiteral("PostProcess.ExposureAdapt");

/// @brief `PostProcess.Fullscreen.Vertex`: the fullscreen triangle every fragment pass reuses.
constexpr Maho::FProgramId KFullscreenVertexProgram =
	Maho::FProgramId::FromLiteral("PostProcess.Fullscreen.Vertex");

/// @brief `PostProcess.ToneMap.Fragment`: AgX / ACES / Reinhard + the LGG grade + IGN dither.
constexpr Maho::FProgramId KToneMapFragmentProgram =
	Maho::FProgramId::FromLiteral("PostProcess.ToneMap.Fragment");

/// @brief `PostProcess.FXAA.Fragment`: FXAA 3.11 Quality.
constexpr Maho::FProgramId KFxaaFragmentProgram =
	Maho::FProgramId::FromLiteral("PostProcess.FXAA.Fragment");

/// @brief `PostProcess.Taa`: the temporal resolve (velocity reproject + YCoCg clamp + history blend).
constexpr Maho::FProgramId KTaaProgram = Maho::FProgramId::FromLiteral("PostProcess.Taa");

/// @brief `PostProcess.Tsr`: the low-res -> target reconstruction + shading rejection.
constexpr Maho::FProgramId KTsrProgram = Maho::FProgramId::FromLiteral("PostProcess.Tsr");

/// @brief `PostProcess.Lens`: the composed bilateral exposure / motion-blur / DOF pass (compute).
///
/// Unlike the ten above, this one is not dispatched by the plugin's own chain: its three kernels are
/// published as GLSL snippets for a CONSUMER pass (`IPostProcess.h` -- "the plugin's own chain never applies
/// them, so a project that does not ask pays nothing for them"). The module is baked into the library all the
/// same, and owning its id here is what makes a rename on either side of the packer boundary a build failure
/// instead of a miss at run time.
constexpr Maho::FProgramId KLensProgram = Maho::FProgramId::FromLiteral("PostProcess.Lens");

// ── WAVE 2C program ids ─────────────────────────────────────────────────────────────────────────
constexpr Maho::FProgramId KBloomPrefilterPhysicalProgram =
	Maho::FProgramId::FromLiteral("PostProcess.BloomPrefilterPhysical");
constexpr Maho::FProgramId KBloomUpsamplePhysicalProgram =
	Maho::FProgramId::FromLiteral("PostProcess.BloomUpsamplePhysical");
constexpr Maho::FProgramId KHistogramUeProgram =
	Maho::FProgramId::FromLiteral("PostProcess.HistogramUe");
constexpr Maho::FProgramId KExposureAdaptUeProgram =
	Maho::FProgramId::FromLiteral("PostProcess.ExposureAdaptUe");
constexpr Maho::FProgramId KCombineLutProgram =
	Maho::FProgramId::FromLiteral("PostProcess.CombineLut");
constexpr Maho::FProgramId KToneMapLutFragmentProgram =
	Maho::FProgramId::FromLiteral("PostProcess.ToneMapLut.Fragment");

/// @brief The plugin's COMPLETE program manifest: the SEVENTEEN ids the offline packer bakes for it.
constexpr std::array<Maho::FProgramId, 17> KPostProcessProgramManifest = { {
	KBloomPrefilterProgram,
	KBloomDownsampleProgram,
	KBloomUpsampleProgram,
	KHistogramProgram,
	KExposureAdaptProgram,
	KFullscreenVertexProgram,
	KToneMapFragmentProgram,
	KFxaaFragmentProgram,
	KTaaProgram,
	KTsrProgram,
	KLensProgram,
	KBloomPrefilterPhysicalProgram,
	KBloomUpsamplePhysicalProgram,
	KHistogramUeProgram,
	KExposureAdaptUeProgram,
	KCombineLutProgram,
	KToneMapLutFragmentProgram,
} };

/// @brief `true` when `Id` is one of the seventeen modules the packer bakes for this plugin.
[[nodiscard]] constexpr bool IsInProgramManifest(const Maho::FProgramId& Id) noexcept
{
	for (const Maho::FProgramId& Entry : KPostProcessProgramManifest)
	{
		if (Entry == Id)
		{
			return true;
		}
	}
	return false;
}

// The ten dispatched ids, proven members of the manifest: an id that is not in the table above is an id the
// offline packer does not bake, and acquiring it would fail on every run instead of at build time.
static_assert(IsInProgramManifest(KBloomPrefilterProgram)
		&& IsInProgramManifest(KBloomDownsampleProgram) && IsInProgramManifest(KBloomUpsampleProgram)
		&& IsInProgramManifest(KHistogramProgram) && IsInProgramManifest(KExposureAdaptProgram)
		&& IsInProgramManifest(KFullscreenVertexProgram) && IsInProgramManifest(KToneMapFragmentProgram)
		&& IsInProgramManifest(KFxaaFragmentProgram) && IsInProgramManifest(KTaaProgram)
		&& IsInProgramManifest(KTsrProgram) && IsInProgramManifest(KBloomPrefilterPhysicalProgram)
		&& IsInProgramManifest(KBloomUpsamplePhysicalProgram) && IsInProgramManifest(KHistogramUeProgram)
		&& IsInProgramManifest(KExposureAdaptUeProgram) && IsInProgramManifest(KCombineLutProgram)
		&& IsInProgramManifest(KToneMapLutFragmentProgram),
	"every program this module acquires MUST be one of the ids `cmake/MahoOfflineShaderPack.py` bakes for "
	"`PostProcess` -- otherwise the pipeline can never be built");

/// @brief The byte size of one parameter block, rounded to a comfortable UBO alignment.
///
/// This is a RING STRIDE, not a block size: it is deliberately larger than every block the ring carries,
/// so a slot can hold `PostProcessBlock` (224), `TaaBlock` (176) or `TsrBlock` (224) without the stride
/// depending on which pass filled it. The three generated sizes are asserted to FIT below, which is what
/// turns a blind `256` into a proven "big enough for every block this ring is asked to hold" -- growing a
/// `.block` past the stride fails the build instead of overrunning the slot at run time.
///
/// @note 外部格式/预算 -- ring STRIDE: a CAPACITY with headroom over three blocks, not a struct layout.
constexpr std::uint64_t KPostProcessParamBytes = 256u;

// The ring stride must hold EVERY block it is asked to hold. These three asserts are the reason the number
// is not a magic one: they read the generated `K<Prefix>BlockBytes`, so a `.block` that grows past the
// stride is a build failure here (in the plugin that owns the ring) instead of a `memcpy` that runs off the
// end of a `CpuToGpu` slot on the first frame that uploads a bigger block.
static_assert(KPostProcessParamBytes >= Maho::PostProcessDetail::KPostProcessBlockBytes,
	"the parameter ring stride must hold the per-frame block (`KPostProcessBlockBytes`, 224 B)");
static_assert(KPostProcessParamBytes >= Maho::PostProcessDetail::KTaaBlockBytes,
	"the parameter ring stride must hold the TAA resolve's own block (`KTaaBlockBytes`, 176 B)");
static_assert(KPostProcessParamBytes >= Maho::PostProcessDetail::KTsrBlockBytes,
	"the parameter ring stride must hold the TSR resolve's own block (`KTsrBlockBytes`, 224 B)");
static_assert(KPostProcessParamBytes >= Maho::PostProcessDetail::KBloomAdvancedBlockBytes
		&& KPostProcessParamBytes >= Maho::PostProcessDetail::KExposureAdvancedBlockBytes
		&& KPostProcessParamBytes >= Maho::PostProcessDetail::KColorGradingBlockBytes,
	"the same 256 B ring holds the WAVE 2C blocks (32 / 32 / 144 B)");

/// @brief How many distinct LDR output formats the lazy graphics pipelines cache.
constexpr std::size_t KPipelineVariants = 4;

/// @brief How many of the five pyramid levels get a progressive-upsample texture.
///
/// `Mip 4` is the coarsest downsample and becomes the BASE of the up chain, so it needs no accumulated
/// peer: 4 upsample steps is exactly the `Pass 6..9` the plan specifies.
constexpr std::uint32_t KUpsampleMipCount = Maho::KBloomMipCount - 1u;

/// @brief One lazily created fullscreen graphics pipeline keyed by its color format.
struct FFullscreenPipeline
{
	Maho::ERHIFormat         ColorFormat = Maho::ERHIFormat::Unknown;
	Maho::FRHIPipelineHandle Pipeline{};
};

/// @brief The `PostProcess`-stage adapter: the whole chain, recorded from a frame-graph pass.
class FPostProcessModule;

class FPostProcessFeature final : public Maho::IRenderFeature
{
public:
	explicit FPostProcessFeature(FPostProcessModule& InOwner) noexcept;

	[[nodiscard]] std::string_view GetName() const noexcept override
	{
		return "PostProcess.Chain";
	}

	[[nodiscard]] Maho::ERenderFeatureStage GetStage() const noexcept override
	{
		return Maho::ERenderFeatureStage::PostProcess;
	}

	bool InitializeResources(Maho::IRenderService& Render, Maho::IRHI& RHI) override;
	void ReleaseResources(Maho::IRHI& RHI) override;
	void SetupPasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv) override;

private:
	FPostProcessModule& Owner;
};

/// @brief How many distinct `HistoryViewId`s may hold a temporal history pair at once.
///
/// Eight covers every realistic split-screen / preview layout without an unbounded allocation. The slots
/// are keyed by `HistoryViewId`; the least-recently-used one is evicted when a ninth view appears, and
/// every slot's textures are destroyed by `ReleaseSizeDependent` / `ReleaseGpuResources` (R14: 0 live
/// handles at shutdown).
constexpr std::uint32_t KHistoryViewSlots = 8u;

/// @brief ONE view's TAA / TSR ping-pong history plus everything the next frame must know about it.
///
/// The history of a view is only meaningful against that view's own output pixels. A split-screen second
/// view, a preview thumbnail or a second player therefore must never make one view's resolve sample the
/// other's image. The module keys this whole record by `FPostProcessFrameDesc::HistoryViewId`; it holds
/// the slot's own extent, ping-pong index, validity and per-image state so a resize or a lens change
/// cannot silently reuse a buffer of the wrong size.
struct FHistoryViewSlot
{
	bool                    bUsed       = false;
	std::uint32_t           ViewId      = 0;
	std::uint32_t           Width       = 0;
	std::uint32_t           Height      = 0;
	std::uint64_t           LastUseTick = 0;

	Maho::FRHITextureHandle TaaHistory[2]{};
	Maho::ERHITextureState  TaaHistoryState[2]{ Maho::ERHITextureState::Undefined,
		 Maho::ERHITextureState::Undefined };
	std::uint32_t           TaaHistoryIndex  = 0;
	bool                    bTaaHistoryValid = false;

	Maho::FRHITextureHandle TsrHistory[2]{};
	Maho::ERHITextureState  TsrHistoryState[2]{ Maho::ERHITextureState::Undefined,
		 Maho::ERHITextureState::Undefined };
	std::uint32_t           TsrHistoryIndex  = 0;
	bool                    bTsrHistoryValid = false;
};

/// @brief The exact subset of `FPostProcessParams` the ACES LUT bake reads (the dirty-cache key).
///
/// A 64-bit hash would risk a collision; this is the actual value record, so "the LUT matches these
/// parameters" is exact. Every field the CombineLUT shader consumes is here; if a future bake input is
/// added, it must be added HERE too or the texture will go stale.
struct FColorGradingKey
{
	float WhiteTemp = 6500.0f;
	float WhiteTint = 0.0f;
	float BlueCorrection = 0.6f;
	float ExpandGamut = 1.0f;
	float ToneCurveAmount = 1.0f;
	float FilmSlope = 0.88f;
	float FilmToe = 0.55f;
	float FilmShoulder = 0.26f;
	float FilmBlackClip = 0.0f;
	float FilmWhiteClip = 0.04f;
	Maho::FVec4 Saturation{ 1.0f, 1.0f, 1.0f, 1.0f };
	Maho::FVec4 Contrast{ 1.0f, 1.0f, 1.0f, 1.0f };
	Maho::FVec4 Gamma{ 1.0f, 1.0f, 1.0f, 1.0f };
	Maho::FVec4 Gain{ 1.0f, 1.0f, 1.0f, 1.0f };
	Maho::FVec4 Offset{ 0.0f, 0.0f, 0.0f, 0.0f };
};

/// @brief `true` when two `FVec4`s are bit-equal component by component.
[[nodiscard]] bool Vec4Equal(const Maho::FVec4& A, const Maho::FVec4& B) noexcept
{
	return A.X == B.X && A.Y == B.Y && A.Z == B.Z && A.W == B.W;
}

/// @brief `true` when the LUT-relevant parameters differ (exact comparison: a float change rebakes).
[[nodiscard]] bool ColorGradingKeyEquals(const FColorGradingKey& A, const FColorGradingKey& B) noexcept
{
	return A.WhiteTemp == B.WhiteTemp && A.WhiteTint == B.WhiteTint
		&& A.BlueCorrection == B.BlueCorrection && A.ExpandGamut == B.ExpandGamut
		&& A.ToneCurveAmount == B.ToneCurveAmount && A.FilmSlope == B.FilmSlope
		&& A.FilmToe == B.FilmToe && A.FilmShoulder == B.FilmShoulder
		&& A.FilmBlackClip == B.FilmBlackClip && A.FilmWhiteClip == B.FilmWhiteClip
		&& Vec4Equal(A.Saturation, B.Saturation) && Vec4Equal(A.Contrast, B.Contrast)
		&& Vec4Equal(A.Gamma, B.Gamma) && Vec4Equal(A.Gain, B.Gain)
		&& Vec4Equal(A.Offset, B.Offset);
}

/// @brief The key the current `FPostProcessParams` implies.
[[nodiscard]] FColorGradingKey MakeColorGradingKey(const Maho::FPostProcessParams& Params) noexcept
{
	FColorGradingKey Key;
	Key.WhiteTemp = Params.WhiteBalanceKelvin;
	Key.WhiteTint = Params.WhiteBalanceTint;
	Key.BlueCorrection = Params.BlueCorrection;
	Key.ExpandGamut = Params.ExpandGamut;
	Key.ToneCurveAmount = Params.ToneCurveAmount;
	Key.FilmSlope = Params.FilmSlope;
	Key.FilmToe = Params.FilmToe;
	Key.FilmShoulder = Params.FilmShoulder;
	Key.FilmBlackClip = Params.FilmBlackClip;
	Key.FilmWhiteClip = Params.FilmWhiteClip;
	Key.Saturation = Params.ColorGrading.Saturation;
	Key.Contrast = Params.ColorGrading.Contrast;
	Key.Gamma = Params.ColorGrading.Gamma;
	Key.Gain = Params.ColorGrading.Gain;
	Key.Offset = Params.ColorGrading.Offset;
	return Key;
}

// Value state only. Allocation, descriptors, and the owner of GPU objects
// outlive any individual submission, including a rejected resize.
struct FPostProcessSubmission
{
	Maho::FPostProcessStats     Stats{};
	bool bExposureNeedsInit = true;
	bool                    bBloomDownRead[Maho::KBloomMipCount]{};
	bool                    bBloomUpRead[KUpsampleMipCount]{};
	Maho::ERHITextureState  IntermediateState = Maho::ERHITextureState::Undefined;
	// The per-`HistoryViewId` temporal history records. The texture HANDLES live here too because the
	// `TrackFrame` transaction must roll the slot table back on a rejected submission; the RHI objects
	// themselves are destroyed by `ReleaseSizeDependent` / `ReleaseGpuResources` and by the rollback's
	// orphan sweep below, never by a plain struct copy.
	std::array<FHistoryViewSlot, KHistoryViewSlots> HistorySlots{};
	std::uint32_t ActiveHistorySlot = 0;
	std::uint64_t HistoryUseCounter = 0;
	/// @brief Bumped every time `ReleaseSizeDependent` discards the size-dependent history. A rejected
	///        frame whose snapshot predates the bump must not restore handles that no longer exist.
	std::uint64_t HistoryEpoch = 0;
	Maho::ERHIBufferState  HistogramState = Maho::ERHIBufferState::Undefined;
	Maho::ERHIBufferState  ExposureState  = Maho::ERHIBufferState::Undefined;
	// The ACES 32^3 LUT bake state. It lives in the snapshot so a rejected `TrackFrame` rolls the
	// "this texture matches these parameters" claim back with the GPU work it claims to describe.
	bool                   bColorGradingLutDirty = true;
	bool                   bColorGradingLutValid = false;
	Maho::ERHITextureState ColorGradingLutState = Maho::ERHITextureState::Undefined;
	FColorGradingKey       ColorGradingLutKey{};
	Maho::FPostProcessFrameDesc CurrentFrame{};
	bool bFrameValid        = false;
};

/// @brief `true` when any of the slot table's TAA / TSR handles is `Handle`.
[[nodiscard]] bool HistoryStateHasHandle(const FPostProcessSubmission& State,
	Maho::FRHITextureHandle Handle) noexcept
{
	if (!Handle.IsValid())
	{
		return false;
	}
	for (const FHistoryViewSlot& Slot : State.HistorySlots)
	{
		for (std::uint32_t Index = 0; Index < 2u; ++Index)
		{
			if (Slot.TaaHistory[Index] == Handle || Slot.TsrHistory[Index] == Handle)
			{
				return true;
			}
		}
	}
	return false;
}

/// @brief The anonymous `PostProcess` module: `IModule` lifecycle plus the whole service.
class FPostProcessModule final
	: public Maho::IModule
	, public Maho::IPostProcessService
	, private FPostProcessSubmission
{
public:
	FPostProcessModule();
	~FPostProcessModule() override;

	void TrackFrame(Maho::IRDGBuilder& Graph, std::size_t Slot) override;

	FPostProcessModule(const FPostProcessModule&)            = delete;
	FPostProcessModule& operator=(const FPostProcessModule&) = delete;

	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ── The CPU reference half ────────────────────────────────────────────────────────────────
	[[nodiscard]] Maho::FVec3 EvaluateAgxCpu(const Maho::FVec3& LinearColor) const override;
	[[nodiscard]] Maho::FVec3 EvaluateAcesCpu(const Maho::FVec3& LinearColor) const override;
	[[nodiscard]] Maho::FVec3 EvaluateReinhardCpu(const Maho::FVec3& LinearColor,
		float WhitePoint) const override;
	[[nodiscard]] Maho::FVec3 EvaluateBloomSoftKneeCpu(const Maho::FVec3& HdrColor, float Threshold,
		float Knee) const override;
	[[nodiscard]] std::uint32_t ComputeLogLuminanceBinCpu(float Luminance, float MinLogLuminance,
		float MaxLogLuminance, std::uint32_t BinCount) const override;
	[[nodiscard]] bool ComputeAverageLogLuminanceCpu(std::span<const std::uint32_t> Bins,
		float MinLogLuminance, float MaxLogLuminance, float LowPercent, float HighPercent,
		float& OutAverageLogLuminance) const override;
	[[nodiscard]] float ComputeExposureFromHistogramCpu(std::span<const std::uint32_t> Bins,
		const Maho::FPostProcessParams& InParams) const override;
	[[nodiscard]] Maho::FVec3 ComputeWhiteBalanceCpu(float Kelvin, float Tint) const override;

	// ── The TAA CPU reference half (W1B.3) ────────────────────────────────────────────────────
	[[nodiscard]] Maho::FVec3 RgbToYCoCgCpu(const Maho::FVec3& Rgb) const override;
	[[nodiscard]] Maho::FVec3 YCoCgToRgbCpu(const Maho::FVec3& YCoCg) const override;
	[[nodiscard]] Maho::FVec3 VarianceClipCpu(const Maho::FVec3& HistoryColor,
		std::span<const Maho::FVec3> CurrentNeighborhood, float VarianceGamma) const override;
	[[nodiscard]] Maho::FTaaReprojection ComputeStaticReprojectionCpu(const Maho::FMat4& CurrInvViewProj,
		const Maho::FMat4& PrevViewProj, float Depth, const Maho::FVec2& Uv,
		const Maho::FVec2& JitterPixels, const Maho::FVec2& PrevJitterPixels, std::uint32_t InWidth,
		std::uint32_t InHeight) const override;
	[[nodiscard]] float ComputeHistoryWeightCpu(float VelocityPixels, bool bDisoccluded,
		const Maho::FTaaParams& TaaParams) const override;

	// ── The GPU half ──────────────────────────────────────────────────────────────────────────
	[[nodiscard]] bool Initialize(const Maho::FPostProcessConfig& InConfig) override;
	void               Shutdown() override;
	[[nodiscard]] bool IsInitialized() const noexcept override;

	void SetParams(const Maho::FPostProcessParams& InParams) override;
	[[nodiscard]] Maho::FPostProcessParams GetParams() const noexcept override
	{
		return Params;
	}

	[[nodiscard]] bool RecordPostProcess(Maho::IRHI& Rhi, Maho::IRHICommandList& List,
		const Maho::FPostProcessFrameDesc& Desc) override;

	void SetFrameDesc(const Maho::FPostProcessFrameDesc& Frame) override
	{
		CurrentFrame = Frame;
		bFrameValid  = true;
	}

	[[nodiscard]] Maho::FRHITextureHandle GetBloomMip(std::uint32_t Mip) const noexcept override
	{
		return (Mip < Maho::KBloomMipCount) ? BloomDown[Mip] : Maho::FRHITextureHandle{};
	}
	[[nodiscard]] Maho::FRHITextureHandle GetBloomUpsampleMip(std::uint32_t Mip) const noexcept override
	{
		return (Mip < KUpsampleMipCount) ? BloomUp[Mip] : Maho::FRHITextureHandle{};
	}
	[[nodiscard]] Maho::FRHIBufferHandle GetHistogramBuffer() const noexcept override
	{
		return HistogramBuffer;
	}
	[[nodiscard]] Maho::FRHIBufferHandle GetExposureBuffer() const noexcept override
	{
		return ExposureBuffer;
	}
	[[nodiscard]] Maho::FRHITextureHandle GetLdrIntermediate() const noexcept override
	{
		return LdrIntermediate;
	}
	[[nodiscard]] std::uint32_t GetBloomWidth(std::uint32_t Mip) const noexcept override
	{
		return (Mip < Maho::KBloomMipCount) ? BloomWidth[Mip] : 0u;
	}
	[[nodiscard]] std::uint32_t GetBloomHeight(std::uint32_t Mip) const noexcept override
	{
		return (Mip < Maho::KBloomMipCount) ? BloomHeight[Mip] : 0u;
	}
	[[nodiscard]] std::uint32_t GetWidth() const noexcept override
	{
		return Width;
	}
	[[nodiscard]] std::uint32_t GetHeight() const noexcept override
	{
		return Height;
	}
	[[nodiscard]] Maho::FPostProcessStats GetStats() const noexcept override
	{
		return Stats;
	}
	[[nodiscard]] Maho::FPostProcessConfig GetConfig() const noexcept override
	{
		return Config;
	}

	// ── The TSR GPU observables (W1B.3) ───────────────────────────────────────────────────────
	[[nodiscard]] Maho::FRHITextureHandle GetTaaColorTexture() const noexcept override
	{
		if (ActiveHistorySlot >= KHistoryViewSlots || !HistorySlots[ActiveHistorySlot].bUsed)
		{
			return {};
		}
		const FHistoryViewSlot& Slot = HistorySlots[ActiveHistorySlot];
		return Slot.TaaHistory[Slot.TaaHistoryIndex];
	}
	[[nodiscard]] std::uint32_t GetTaaHistoryIndex() const noexcept override
	{
		if (ActiveHistorySlot >= KHistoryViewSlots || !HistorySlots[ActiveHistorySlot].bUsed)
		{
			return 0u;
		}
		return HistorySlots[ActiveHistorySlot].TaaHistoryIndex;
	}

	// ── The W3.1 CPU reference half (TSR + the volume blender + the lens kernels) ─────────────
	[[nodiscard]] Maho::FTsrShadingRejection EvaluateTsrShadingRejectionCpu(
		const Maho::FVec3& CurrentColor, const Maho::FVec3& HistoryColor,
		std::span<const Maho::FVec3> LowResolutionNeighbourhood,
		const Maho::FTsrAdvancedParams& TsrParams) const override;
	[[nodiscard]] Maho::FVec2 SmoothReprojectionFieldCpu(const Maho::FVec2& CenterVelocity,
		std::span<const Maho::FVec2> NeighbourVelocities, const Maho::FVec2& PixelScale,
		float OutlierPixels, float Strength) const override;
	[[nodiscard]] Maho::FVec3 ReconstructTsrUpsampleCpu(
		std::span<const Maho::FVec3> LowResolutionColor, std::uint32_t LowWidth,
		std::uint32_t LowHeight, const Maho::FVec2& TargetUv, float Sharpness) const override;
	[[nodiscard]] Maho::FPostProcessVolumeBlendResult EvaluatePostProcessVolumesCpu(
		const Maho::FVec3& CameraPos, std::span<const Maho::FPostProcessVolumeDesc> Volumes,
		const Maho::FPostProcessParams& BaseParams) const override;
	[[nodiscard]] float ComputeLocalExposureGainCpu(const Maho::FVec3& CenterColor,
		std::span<const Maho::FVec3> Neighbourhood,
		std::span<const float> NeighbourDistancePixels,
		const Maho::FLocalExposureParams& LocalExposureParams) const override;
	[[nodiscard]] Maho::FVec3 ApplyLocalExposureCpu(const Maho::FVec3& HdrColor,
		std::span<const Maho::FVec3> Neighbourhood,
		std::span<const float> NeighbourDistancePixels,
		const Maho::FLocalExposureParams& LocalExposureParams) const override;
	[[nodiscard]] Maho::FMotionBlurKernel ComputeMotionBlurKernelCpu(const Maho::FVec2& VelocityUv,
		std::uint32_t InWidth, std::uint32_t InHeight,
		const Maho::FMotionBlurParams& MotionBlurParams) const override;
	[[nodiscard]] float ComputeCircleOfConfusionPixelsCpu(float ViewDepthMeters,
		const Maho::FDepthOfFieldParams& DepthOfFieldParams,
		std::uint32_t ResolutionHeight) const override;
	[[nodiscard]] float ComputeHyperfocalDistanceMetersCpu(
		const Maho::FDepthOfFieldParams& DepthOfFieldParams,
		std::uint32_t ResolutionHeight) const override;

	// ── The TSR GPU observables (W3.1) ────────────────────────────────────────────────────────
	[[nodiscard]] Maho::FRHITextureHandle GetTsrColorTexture() const noexcept override
	{
		if (ActiveHistorySlot >= KHistoryViewSlots || !HistorySlots[ActiveHistorySlot].bUsed)
		{
			return {};
		}
		const FHistoryViewSlot& Slot = HistorySlots[ActiveHistorySlot];
		return Slot.TsrHistory[Slot.TsrHistoryIndex];
	}
	[[nodiscard]] std::uint32_t GetTsrHistoryIndex() const noexcept override
	{
		if (ActiveHistorySlot >= KHistoryViewSlots || !HistorySlots[ActiveHistorySlot].bUsed)
		{
			return 0u;
		}
		return HistorySlots[ActiveHistorySlot].TsrHistoryIndex;
	}
	[[nodiscard]] std::uint32_t GetTsrInternalWidth() const noexcept override
	{
		return TsrInternalWidth;
	}
	[[nodiscard]] std::uint32_t GetTsrInternalHeight() const noexcept override
	{
		return TsrInternalHeight;
	}

	/// @brief The SAME teardown the feature performs; idempotent and safe at any time.
	void ReleaseGpuResources(Maho::IRHI& Rhi);

	/// @brief The feature's `PostProcess` contribution (the whole chain, in one RDG pass).
	void SetupFramePasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv);

private:
	/// @brief Clamps `Config` into every documented hardware / format bound.
	void NormalizeConfig(const Maho::FPostProcessConfig& InConfig);

	/// @brief Re-probes `GetRHI()` / `GetRenderService()` and registers the feature when one appears.
	void RebindOptionalServices();

	/// @brief Creates the pyramid / intermediate for `InWidth` x `InHeight` (re-creating on resize).
	[[nodiscard]] bool EnsureGpuResources(std::uint32_t InWidth, std::uint32_t InHeight);

	/// @brief Creates the size-independent half: the two buffers, the fallback and the pipelines.
	[[nodiscard]] bool EnsureStaticResources();

	/// @brief Fills `Out` from `Params` and this frame's `Desc`.
	void FillGpuParams(const Maho::FPostProcessFrameDesc& Desc,
		Maho::FPostProcessGpuParams& Out) const noexcept;

	/// @brief Fills the TAA block from `Params`/`Desc` and `bReset`.
	void FillTaaGpuParams(const Maho::FPostProcessFrameDesc& Desc, bool bReset,
		Maho::FTaaGpuParams& Out) const noexcept;

	/// @brief Fills the TSR block from `Params`/`Desc` and `bReset`.
	void FillTsrGpuParams(const Maho::FPostProcessFrameDesc& Desc, bool bReset,
		Maho::FTsrGpuParams& Out) const noexcept;

	/// @brief Fills the WAVE 2C physical-Bloom controls.
	void FillBloomAdvancedParams(Maho::FBloomAdvancedGpuParams& Out) const noexcept;
	/// @brief Fills the WAVE 2C histogram / eye-adaptation controls.
	void FillExposureAdvancedParams(bool bForceTarget,
		Maho::FExposureAdvancedGpuParams& Out) const noexcept;
	/// @brief Fills the WAVE 2C ACES LUT bake inputs.
	void FillColorGradingParams(Maho::FColorGradingGpuParams& Out) const noexcept;

	/// @brief The pair of parameter blocks one frame consumes (the post-process block and the TAA one).
	struct FFrameParamBlocks
	{
		Maho::FRHIBufferHandle Main{};
		Maho::FRHIBufferHandle Taa{};
		Maho::FRHIBufferHandle Tsr{};
		// WAVE 2C: the three appended blocks (`binding 1` controls and the LUT bake inputs).
		Maho::FRHIBufferHandle BloomAdvanced{};
		Maho::FRHIBufferHandle ExposureAdvanced{};
		Maho::FRHIBufferHandle ColorGrading{};
	};

	/// @brief Uploads both parameter blocks into the ring and returns the slot they landed in.
	[[nodiscard]] FFrameParamBlocks AcquireParamBlocks(const Maho::FPostProcessFrameDesc& Desc,
		bool bInitializeExposure, bool bTaaReset);

	/// @brief The number of samples the current pipeline configuration may be anti-aliased with.
	void NormalizeTaaParams(Maho::FPostProcessParams& InOut) const noexcept;

	/// @brief Clamps the W3.1 TSR block and the three lens blocks into every documented bound.
	void NormalizeWave3Params(Maho::FPostProcessParams& InOut) const noexcept;

	/// @brief `true` when this frame really runs the TAA resolve (mode + switch + a usable depth buffer).
	[[nodiscard]] bool ShouldRunTaa(const Maho::FPostProcessFrameDesc& Desc) const noexcept;

	/// @brief `true` when this frame really runs the TSR resolve (mode + switch + a usable depth buffer).
	[[nodiscard]] bool ShouldRunTsr(const Maho::FPostProcessFrameDesc& Desc) const noexcept;

	/// @brief Re-derives `TsrInternalWidth/Height` from `Params.Tsr.RenderScale` and the target extent.
	void RefreshTsrInternalExtent() noexcept;

	/// @brief Finds the history slot already keyed by `ViewId`, or `nullptr`.
	[[nodiscard]] FHistoryViewSlot* FindHistoryViewSlot(std::uint32_t ViewId) noexcept;
	[[nodiscard]] const FHistoryViewSlot* FindHistoryViewSlot(std::uint32_t ViewId) const noexcept;
	[[nodiscard]] std::uint32_t FindHistoryViewSlotIndex(std::uint32_t ViewId) const noexcept;

	/// @brief Returns the slot for `ViewId`, creating its requested pair(s) and evicting the LRU slot if
	///        the table is full. `nullptr` means no device / no extent / allocation failure.
	///
	/// A slot is created ONLY for the pair the frame actually needs (TAA or TSR), so a project that only
	/// ever enables TAA pays for no TSR target and vice versa. The frame that triggers the allocation
	/// also takes the reset path, so the pair is written before it is ever sampled.
	[[nodiscard]] FHistoryViewSlot* EnsureHistoryViewSlot(std::uint32_t ViewId, bool bNeedTaa,
		bool bNeedTsr) noexcept;

	/// @brief Creates the two `R16G16B16A16_SFloat` history textures of one pair, all-or-nothing.
	[[nodiscard]] bool CreateHistoryPair(const char* DebugName,
		Maho::FRHITextureHandle (&OutPair)[2]) noexcept;

	/// @brief Destroys a slot's textures and clears the whole record (extent included).
	void DestroyHistorySlot(FHistoryViewSlot& Slot) noexcept;

	/// @brief Destroys every slot's textures and clears the table.
	void DestroyAllHistorySlots() noexcept;

	/// @brief Restores the temporal history part of a rejected `TrackFrame` transaction.
	///
	/// Destroys handles the failed frame created, drops snapshotted slots whose handles were evicted (or
	/// replaced by a resize) so the rollback can never resurrect a stale handle, and — when the frame
	/// also recreated the size-dependent resources — clears the table instead of restoring dead handles.
	void RejectHistoryFrame(FPostProcessSubmission& Saved) noexcept;

	/// @brief Lazily creates the fullscreen graphics pipeline for `(ColorFormat, FragmentProgram)`.
	///
	/// The vertex stage is always `PostProcess.Fullscreen.Vertex`; `FragmentProgram` is one of the two
	/// precompiled fragment ids (tone map / FXAA), so a variant is a descriptor difference, never a different
	/// GLSL text spliced at run time.
	[[nodiscard]] Maho::FRHIPipelineHandle EnsureFullscreenPipeline(std::span<FFullscreenPipeline> Cache,
		Maho::ERHIFormat ColorFormat, const Maho::FProgramId& FragmentProgram,
		std::uint32_t UniformBindingCount, std::uint32_t SampledCount, std::uint32_t StorageBufferCount,
		const char* DebugName);

	/// @brief Records the whole chain; requires `EnsureGpuResources` to have succeeded.
	bool RecordChain(Maho::IRHICommandList& List, const FFrameParamBlocks& Blocks,
		const Maho::FPostProcessFrameDesc& Desc);

	/// @brief Records the TAA resolve and returns the HDR image the rest of the chain must consume.
	///
	/// `{}` means "the chain keeps `Desc.SceneColor`", which is exactly what happens when the frame did
	/// not ask for TAA (every pre-existing caller) or did not provide a depth buffer.
	[[nodiscard]] Maho::FRHITextureHandle RecordTaa(Maho::IRHICommandList& List,
		Maho::FRHIBufferHandle TaaBlock, const Maho::FPostProcessFrameDesc& Desc,
		std::uint32_t HistorySlot);

	/// @brief Records the TSR resolve (the low-res -> target reconstruction) into the TSR ping-pong pair.
	///
	/// `{}` means "the chain keeps `Desc.SceneColor`" -- a frame that asked for TSR without a depth buffer
	/// degrades to no temporal pass instead of sampling an uninitialised history.
	[[nodiscard]] Maho::FRHITextureHandle RecordTsr(Maho::IRHICommandList& List,
		Maho::FRHIBufferHandle TsrBlock, const Maho::FPostProcessFrameDesc& Desc,
		std::uint32_t HistorySlot);

	/// @brief Records the 1 + 4 + 4 Bloom passes.
	void RecordBloom(Maho::IRHICommandList& List, Maho::FRHIBufferHandle Block,
		Maho::FRHIBufferHandle BloomAdvancedBlock, Maho::FRHITextureHandle Scene);
	/// @brief Records the histogram + the adaptation (the exposure buffer ends up `ShaderRead`).
	void RecordExposure(Maho::IRHICommandList& List, Maho::FRHIBufferHandle Block,
		Maho::FRHIBufferHandle ExposureAdvancedBlock, Maho::FRHITextureHandle Scene);
	/// @brief Records the tone-map draw into `Target`.
	void RecordToneMap(Maho::IRHICommandList& List, Maho::FRHIBufferHandle Block,
		Maho::FRHIBufferHandle BloomAdvancedBlock, Maho::FRHITextureHandle Scene,
		Maho::FRHITextureHandle Target, Maho::ERHIFormat TargetFormat, Maho::FRHITextureHandle Bloom);
	/// @brief Records the WAVE 2C ACES LUT tone-map draw into `Target` (samples the baked 3D LUT).
	void RecordToneMapLut(Maho::IRHICommandList& List, Maho::FRHIBufferHandle Block,
		Maho::FRHIBufferHandle BloomAdvancedBlock, Maho::FRHITextureHandle Scene,
		Maho::FRHITextureHandle Target, Maho::ERHIFormat TargetFormat, Maho::FRHITextureHandle Bloom);
	/// @brief Records the CombineLUT compute dispatch into the persistent 3D LUT.
	void RecordCombineLut(Maho::IRHICommandList& List, Maho::FRHIBufferHandle ColorGradingBlock);
	/// @brief Records the FXAA draw from `Source` into `Target`.
	void RecordFxaa(Maho::IRHICommandList& List, Maho::FRHIBufferHandle Block,
		Maho::FRHITextureHandle Source, Maho::FRHITextureHandle Target, Maho::ERHIFormat TargetFormat);

	/// @brief Destroys the size-dependent textures only (the pyramid + the intermediate).
	void ReleaseSizeDependent(Maho::IRHI& Rhi);

	/// @brief `BufferBarrier` only when the state actually changes (and remembers the new one).
	static void TransitionBuffer(Maho::IRHICommandList& List, Maho::FRHIBufferHandle Buffer,
		Maho::ERHIBufferState& Cursor, Maho::ERHIBufferState NewState);

	// ── State ─────────────────────────────────────────────────────────────────────────────────
	Maho::IRHI*           RHI    = nullptr;
	Maho::IRenderService* Render = nullptr;
	Maho::FPostProcessConfig Config{};
	Maho::FPostProcessParams Params{};

	bool bTrackingFrame = false;
	std::size_t AdmittedSlot = 0;
	bool bInitialized = false;
	bool bFeatureRegistered = false;

	std::uint32_t Width  = 0;
	std::uint32_t Height = 0;

	Maho::FRHITextureHandle BloomDown[Maho::KBloomMipCount]{};
	Maho::FRHITextureHandle BloomUp[KUpsampleMipCount]{};
	std::uint32_t           BloomWidth[Maho::KBloomMipCount]{};
	std::uint32_t           BloomHeight[Maho::KBloomMipCount]{};

	Maho::FRHITextureHandle LdrIntermediate{};
	Maho::FRHITextureHandle BlackFallback{};
	/// @brief The WAVE 2C persistent 32x32x32 RGBA16F color-grading LUT (baked on parameter change).
	Maho::FRHITextureHandle ColorGradingLut{};

	// ── TAA / TSR (W1B.3 / W3.1) ───────────────────────────────────────────────────────────────
	//
	// The history ping-pong pairs are owned by `HistorySlots`, one record per `HistoryViewId`. Each record
	// carries its own two `R16G16B16A16_SFloat` images, extent, index, validity and per-image state; the
	// resolve reads one image and writes the other, so no image is ever sampled and written by the same
	// dispatch. The pipelines are size-independent and shared by every slot.
	Maho::FRHIComputePipelineHandle TaaPipeline{};
	std::uint32_t                   TsrInternalWidth = 0;
	std::uint32_t                   TsrInternalHeight = 0;
	Maho::FRHIComputePipelineHandle TsrPipeline{};

	Maho::FRHIBufferHandle HistogramBuffer{};
	Maho::FRHIBufferHandle ExposureBuffer{};

	std::vector<Maho::FRHIBufferHandle> ParamBlocks;
	std::size_t                         ParamCursor = 0;
	/// @brief The TAA parameter ring: same slot count / stride as `ParamBlocks`, a SEPARATE binding.
	std::vector<Maho::FRHIBufferHandle> TaaParamBlocks;
	/// @brief The TSR parameter ring: same slot count / stride, its own `binding 0` in its own pipeline.
	std::vector<Maho::FRHIBufferHandle> TsrParamBlocks;
	/// @brief The WAVE 2C rings (same slot count / stride): the three appended uniform blocks.
	std::vector<Maho::FRHIBufferHandle> BloomAdvancedParamBlocks;
	std::vector<Maho::FRHIBufferHandle> ExposureAdvancedParamBlocks;
	std::vector<Maho::FRHIBufferHandle> ColorGradingParamBlocks;

	Maho::FRHIComputePipelineHandle PrefilterPipeline{};
	Maho::FRHIComputePipelineHandle DownsamplePipeline{};
	Maho::FRHIComputePipelineHandle UpsamplePipeline{};
	Maho::FRHIComputePipelineHandle HistogramPipeline{};
	Maho::FRHIComputePipelineHandle AdaptPipeline{};
	// WAVE 2C compute pipelines.
	Maho::FRHIComputePipelineHandle PrefilterPhysicalPipeline{};
	Maho::FRHIComputePipelineHandle UpsamplePhysicalPipeline{};
	Maho::FRHIComputePipelineHandle HistogramUePipeline{};
	Maho::FRHIComputePipelineHandle AdaptUePipeline{};
	Maho::FRHIComputePipelineHandle CombineLutPipeline{};

	std::array<FFullscreenPipeline, KPipelineVariants> ToneMapVariants{};
	std::array<FFullscreenPipeline, KPipelineVariants> ToneMapLutVariants{};
	std::array<FFullscreenPipeline, KPipelineVariants> FxaaVariants{};


	FPostProcessFeature Feature;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The feature adapter
// ══════════════════════════════════════════════════════════════════════════════════════════════════

FPostProcessFeature::FPostProcessFeature(FPostProcessModule& InOwner) noexcept
	: Owner(InOwner)
{
}

bool FPostProcessFeature::InitializeResources(Maho::IRenderService& Render, Maho::IRHI& Rhi)
{
	// The module owns every GPU object and creates them in `Initialize`, so the feature itself has
	// nothing to allocate here.
	(void)Render;
	(void)Rhi;
	return true;
}

void FPostProcessFeature::ReleaseResources(Maho::IRHI& Rhi)
{
	// Idempotent: the renderer calls this BEFORE the device goes away, which is the only window in
	// which the pyramid and the buffers can be destroyed without leaking a GPU handle.
	Owner.ReleaseGpuResources(Rhi);
}

void FPostProcessFeature::SetupPasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv)
{
	Owner.SetupFramePasses(RDG, Adv);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════════

FPostProcessModule::FPostProcessModule()
	: Feature(*this)
{
	ParamBlocks.reserve(KPostProcessParamSlots);
	TaaParamBlocks.reserve(KPostProcessParamSlots);
	TsrParamBlocks.reserve(KPostProcessParamSlots);
	BloomAdvancedParamBlocks.reserve(KPostProcessParamSlots);
	ExposureAdvancedParamBlocks.reserve(KPostProcessParamSlots);
	ColorGradingParamBlocks.reserve(KPostProcessParamSlots);
}

FPostProcessModule::~FPostProcessModule() = default;

bool FPostProcessModule::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetPostProcess() != nullptr)
	{
		MAHO_LOG_ERROR("PostProcess", "an IPostProcessService is already registered; refusing a second");
		return false;
	}

	// The device / renderer are OPTIONAL: a cook process installs this DLL and grades the whole CPU
	// reference surface (the three tone curves, the soft knee, the histogram reduction) with no GPU.
	RebindOptionalServices();

	if (!Context.Services.Register<Maho::IPostProcessService>(
			static_cast<Maho::IPostProcessService*>(this)))
	{
		MAHO_LOG_ERROR("PostProcess", "the IPostProcessService slot was rejected by the service registry");
		return false;
	}

	MAHO_LOG_INFO("PostProcess",
		"installed ({}x{} Bloom pyramid: Karis prefilter + 13-tap downsample + 9-tap tent upsample; "
		"{}x{} log-luminance histogram auto exposure; AgX / ACES / Reinhard tone maps; Lift/Gamma/Gain "
		"+ white balance + vignette + IGN dither; FXAA 3.11); features {}",
		Maho::KBloomMipCount, Maho::KBloomMipCount,
		Maho::KPostProcessHistogramBins, Maho::KPostProcessHistogramBins,
		bFeatureRegistered ? "registered (PostProcess)" : "not registered (no renderer installed)");
	return true;
}

void FPostProcessModule::RebindOptionalServices()
{
	if (RHI == nullptr)
	{
		RHI = Maho::GetRHI();
	}
	if (Render == nullptr)
	{
		Render = Maho::GetRenderService();
	}
	if (Render != nullptr && !bFeatureRegistered)
	{
		bFeatureRegistered = Render->RegisterFeature(&Feature);
		if (!bFeatureRegistered)
		{
			MAHO_LOG_ERROR("PostProcess", "RegisterFeature('{}') was rejected", Feature.GetName());
		}
	}
}

void FPostProcessModule::Shutdown(Maho::FModuleContext& Context)
{
	// ORDER: the GPU objects, then the hosted feature registration, then the service slot itself.
	if (RHI != nullptr)
	{
		ReleaseGpuResources(*RHI);
	}

	if (Maho::IRenderService* RenderService = Maho::GetRenderService())
	{
		if (bFeatureRegistered)
		{
			(void)RenderService->UnregisterFeature(&Feature);
		}
	}
	bFeatureRegistered = false;

	(void)Context.Services.Unregister<Maho::IPostProcessService>(
		static_cast<Maho::IPostProcessService*>(this));
	MAHO_LOG_INFO("PostProcess", "shut down (the Bloom pyramid, both buffers and the ring released)");
}

void FPostProcessModule::Shutdown()
{
	if (RHI != nullptr)
	{
		ReleaseGpuResources(*RHI);
	}
	bInitialized = false;
}

bool FPostProcessModule::IsInitialized() const noexcept
{
	return bInitialized;
}

void FPostProcessModule::SetParams(const Maho::FPostProcessParams& InParams)
{
	// WAVE 2C: the LUT bake is cached until one of its INPUTS changes. Compare the exact key (not a
	// hash) so a colour-grading tweak in a volume or a white-balance change must rebake, while a host
	// that calls `SetParams` every frame with the same values pays nothing.
	if (!ColorGradingKeyEquals(MakeColorGradingKey(Params), MakeColorGradingKey(InParams)))
	{
		bColorGradingLutDirty = true;
	}
	Params = InParams;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The CPU reference half
// ══════════════════════════════════════════════════════════════════════════════════════════════════

Maho::FVec3 FPostProcessModule::EvaluateAgxCpu(const Maho::FVec3& LinearColor) const
{
	return Maho::PostProcessDetail::EvaluateAgx(LinearColor);
}

Maho::FVec3 FPostProcessModule::EvaluateAcesCpu(const Maho::FVec3& LinearColor) const
{
	return Maho::PostProcessDetail::EvaluateAces(LinearColor);
}

Maho::FVec3 FPostProcessModule::EvaluateReinhardCpu(const Maho::FVec3& LinearColor,
	float WhitePoint) const
{
	return Maho::PostProcessDetail::EvaluateReinhard(LinearColor, WhitePoint);
}

Maho::FVec3 FPostProcessModule::EvaluateBloomSoftKneeCpu(const Maho::FVec3& HdrColor,
	float Threshold, float Knee) const
{
	return Maho::PostProcessDetail::BloomSoftKnee(HdrColor, Threshold, Knee);
}

std::uint32_t FPostProcessModule::ComputeLogLuminanceBinCpu(float Luminance, float MinLogLuminance,
	float MaxLogLuminance, std::uint32_t BinCount) const
{
	return Maho::PostProcessDetail::LogLuminanceBin(Luminance, MinLogLuminance, MaxLogLuminance,
		BinCount);
}

bool FPostProcessModule::ComputeAverageLogLuminanceCpu(std::span<const std::uint32_t> Bins,
	float MinLogLuminance, float MaxLogLuminance, float LowPercent, float HighPercent,
	float& OutAverageLogLuminance) const
{
	return Maho::PostProcessDetail::AverageLogLuminance(Bins, MinLogLuminance, MaxLogLuminance,
		LowPercent, HighPercent, OutAverageLogLuminance);
}

float FPostProcessModule::ComputeExposureFromHistogramCpu(std::span<const std::uint32_t> Bins,
	const Maho::FPostProcessParams& InParams) const
{
	return Maho::PostProcessDetail::ExposureFromHistogram(Bins, InParams);
}

Maho::FVec3 FPostProcessModule::ComputeWhiteBalanceCpu(float Kelvin, float Tint) const
{
	return Maho::PostProcessDetail::WhiteBalance(Kelvin, Tint);
}

// ── The TAA CPU reference half (W1B.3) ─────────────────────────────────────────────────────────────

Maho::FVec3 FPostProcessModule::RgbToYCoCgCpu(const Maho::FVec3& Rgb) const
{
	return Maho::PostProcessDetail::RgbToYCoCg(Rgb);
}

Maho::FVec3 FPostProcessModule::YCoCgToRgbCpu(const Maho::FVec3& YCoCg) const
{
	return Maho::PostProcessDetail::YCoCgToRgb(YCoCg);
}

Maho::FVec3 FPostProcessModule::VarianceClipCpu(const Maho::FVec3& HistoryColor,
	std::span<const Maho::FVec3> CurrentNeighborhood, float VarianceGamma) const
{
	return Maho::PostProcessDetail::VarianceClip(HistoryColor, CurrentNeighborhood, VarianceGamma);
}

Maho::FTaaReprojection FPostProcessModule::ComputeStaticReprojectionCpu(
	const Maho::FMat4& CurrInvViewProj, const Maho::FMat4& PrevViewProj, float Depth,
	const Maho::FVec2& Uv, const Maho::FVec2& JitterPixels, const Maho::FVec2& PrevJitterPixels,
	std::uint32_t InWidth, std::uint32_t InHeight) const
{
	return Maho::PostProcessComputeStaticReprojection(CurrInvViewProj, PrevViewProj, Depth, Uv,
		JitterPixels, PrevJitterPixels, InWidth, InHeight);
}

float FPostProcessModule::ComputeHistoryWeightCpu(float VelocityPixels, bool bDisoccluded,
	const Maho::FTaaParams& TaaParams) const
{
	return Maho::PostProcessDetail::HistoryWeight(VelocityPixels, bDisoccluded, TaaParams);
}

// ── The W3.1 CPU reference half (TSR + the volume blender + the lens kernels) ────────────────────
//
// Every one of these is a one-line delegation to `PostProcessDetail`, which is the SAME text the GLSL
// snippets (`KPostProcessTsrGlsl` / `KPostProcessLensGlsl`) carry. The delegation exists instead of the
// test including the private header, so a consumer (and the acceptance suite) grades the math ACROSS the
// DLL boundary -- a divergence between the header-only instantiation and the DLL's would be caught.

Maho::FTsrShadingRejection FPostProcessModule::EvaluateTsrShadingRejectionCpu(
	const Maho::FVec3& CurrentColor, const Maho::FVec3& HistoryColor,
	std::span<const Maho::FVec3> LowResolutionNeighbourhood,
	const Maho::FTsrAdvancedParams& TsrParams) const
{
	return Maho::PostProcessDetail::TsrShadingRejection(CurrentColor, HistoryColor,
		LowResolutionNeighbourhood, TsrParams);
}

Maho::FVec2 FPostProcessModule::SmoothReprojectionFieldCpu(const Maho::FVec2& CenterVelocity,
	std::span<const Maho::FVec2> NeighbourVelocities, const Maho::FVec2& PixelScale,
	float OutlierPixels, float Strength) const
{
	return Maho::PostProcessDetail::SmoothReprojectionField(CenterVelocity, NeighbourVelocities,
		PixelScale, OutlierPixels, Strength);
}

Maho::FVec3 FPostProcessModule::ReconstructTsrUpsampleCpu(
	std::span<const Maho::FVec3> LowResolutionColor, std::uint32_t LowWidth, std::uint32_t LowHeight,
	const Maho::FVec2& TargetUv, float Sharpness) const
{
	return Maho::PostProcessDetail::TsrReconstructUpsample(LowResolutionColor, LowWidth, LowHeight,
		TargetUv, Sharpness);
}

Maho::FPostProcessVolumeBlendResult FPostProcessModule::EvaluatePostProcessVolumesCpu(
	const Maho::FVec3& CameraPos, std::span<const Maho::FPostProcessVolumeDesc> Volumes,
	const Maho::FPostProcessParams& BaseParams) const
{
	return Maho::EvaluatePostProcessVolumes(CameraPos, Volumes, BaseParams);
}

float FPostProcessModule::ComputeLocalExposureGainCpu(const Maho::FVec3& CenterColor,
	std::span<const Maho::FVec3> Neighbourhood, std::span<const float> NeighbourDistancePixels,
	const Maho::FLocalExposureParams& LocalExposureParams) const
{
	return Maho::PostProcessDetail::LocalExposureGain(CenterColor, Neighbourhood,
		NeighbourDistancePixels, LocalExposureParams);
}

Maho::FVec3 FPostProcessModule::ApplyLocalExposureCpu(const Maho::FVec3& HdrColor,
	std::span<const Maho::FVec3> Neighbourhood, std::span<const float> NeighbourDistancePixels,
	const Maho::FLocalExposureParams& LocalExposureParams) const
{
	return Maho::PostProcessDetail::ApplyLocalExposure(HdrColor, Neighbourhood,
		NeighbourDistancePixels, LocalExposureParams);
}

Maho::FMotionBlurKernel FPostProcessModule::ComputeMotionBlurKernelCpu(const Maho::FVec2& VelocityUv,
	std::uint32_t InWidth, std::uint32_t InHeight,
	const Maho::FMotionBlurParams& MotionBlurParams) const
{
	return Maho::PostProcessDetail::MotionBlurKernel(VelocityUv, InWidth, InHeight, MotionBlurParams);
}

float FPostProcessModule::ComputeCircleOfConfusionPixelsCpu(float ViewDepthMeters,
	const Maho::FDepthOfFieldParams& DepthOfFieldParams, std::uint32_t ResolutionHeight) const
{
	return Maho::PostProcessDetail::CircleOfConfusionPixels(ViewDepthMeters, DepthOfFieldParams,
		ResolutionHeight);
}

float FPostProcessModule::ComputeHyperfocalDistanceMetersCpu(
	const Maho::FDepthOfFieldParams& DepthOfFieldParams, std::uint32_t ResolutionHeight) const
{
	return Maho::PostProcessDetail::HyperfocalDistanceMeters(DepthOfFieldParams, ResolutionHeight);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// GPU lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FPostProcessModule::NormalizeConfig(const Maho::FPostProcessConfig& InConfig)
{
	Config = InConfig;
	Config.Params.BloomThreshold = (std::max)(0.0f, Config.Params.BloomThreshold);
	Config.Params.BloomKnee      = (std::max)(0.0f, Config.Params.BloomKnee);
	Config.Params.BloomIntensity = (std::max)(0.0f, Config.Params.BloomIntensity);
	Config.Params.BloomRadius    = (std::max)(0.0f, (std::min)(Config.Params.BloomRadius, 8.0f));
	Config.Params.KeyValue       = (std::max)(Config.Params.KeyValue, 1.0e-4f);
	Config.Params.LowPercent     = (std::max)(0.0f, (std::min)(Config.Params.LowPercent, 0.99f));
	Config.Params.HighPercent    = (std::max)(Config.Params.LowPercent + 1.0e-4f,
		(std::min)(Config.Params.HighPercent, 1.0f));
	Config.Params.MinLogLuminance = (std::max)(-40.0f, (std::min)(Config.Params.MinLogLuminance, 40.0f));
	Config.Params.MaxLogLuminance = (std::max)(Config.Params.MinLogLuminance + 1.0f,
		(std::min)(Config.Params.MaxLogLuminance, 40.0f));
	Config.Params.AdaptSpeedUp    = (std::max)(0.0f, Config.Params.AdaptSpeedUp);
	Config.Params.AdaptSpeedDown  = (std::max)(0.0f, Config.Params.AdaptSpeedDown);
	Config.Params.ExposureCompensation = (std::max)(0.0f, Config.Params.ExposureCompensation);
	// Gap #3: the auto-exposure EV100 window. Ordered (`Min <= Max`), bounded to the range an eye can
	// physically adapt inside, and finite -- a `-inf` here would ask the histogram path for an infinite
	// exposure and a `+inf` for a black frame, so the clamp is a correctness rule, not a look.
	Config.Params.MinEV100 = (std::max)(-20.0f, (std::min)(Config.Params.MinEV100, 20.0f));
	Config.Params.MaxEV100 = (std::max)(-20.0f, (std::min)(Config.Params.MaxEV100, 20.0f));
	if (Config.Params.MinEV100 > Config.Params.MaxEV100)
	{
		const float Swap       = Config.Params.MinEV100;
		Config.Params.MinEV100 = Config.Params.MaxEV100;
		Config.Params.MaxEV100 = Swap;
	}
	Config.Params.WhitePoint      = (std::max)(1.0e-3f, Config.Params.WhitePoint);
	Config.Params.Contrast        = (std::max)(0.0f, Config.Params.Contrast);
	Config.Params.Saturation      = (std::max)(0.0f, Config.Params.Saturation);
	Config.Params.VignetteIntensity = (std::max)(0.0f, (std::min)(Config.Params.VignetteIntensity, 1.0f));
	Config.Params.VignetteStart   = (std::max)(0.0f, (std::min)(Config.Params.VignetteStart, 1.0f));
	Config.Params.DitherStrength  = (std::max)(0.0f, Config.Params.DitherStrength);
	Config.Params.FxaaSubpixel    = (std::max)(0.0f, (std::min)(Config.Params.FxaaSubpixel, 1.0f));
	Config.Params.FxaaEdgeThreshold = (std::max)(0.0f, Config.Params.FxaaEdgeThreshold);
	Config.Params.FxaaEdgeThresholdMin = (std::max)(0.0f, Config.Params.FxaaEdgeThresholdMin);
	NormalizeTaaParams(Config.Params);
	NormalizeWave3Params(Config.Params);
	// WAVE 2C: the physical-Bloom / UE exposure / ACES LUT inputs. These are the documented bounds of
	// each new control, not look shaping: a scatter outside [0,1] could extrapolate the convex mix, a
	// negative gamma would make the LUT's `pow` a NaN farm, and an out-of-range white temperature has
	// no physical chromaticity in the reference formulas.
	Config.Params.BloomScatter = (std::max)(0.0f, (std::min)(Config.Params.BloomScatter, 1.0f));
	Config.Params.EyeAdaptationStartDistance = (std::max)(0.0f,
		(std::min)(Config.Params.EyeAdaptationStartDistance, 100.0f));
	Config.Params.BlackHistogramBucketInfluence = (std::max)(0.0f,
		(std::min)(Config.Params.BlackHistogramBucketInfluence, 1.0f));
	Config.Params.BlueCorrection = (std::max)(0.0f, (std::min)(Config.Params.BlueCorrection, 1.0f));
	Config.Params.ExpandGamut = (std::max)(0.0f, (std::min)(Config.Params.ExpandGamut, 1.0f));
	Config.Params.ToneCurveAmount = (std::max)(0.0f, (std::min)(Config.Params.ToneCurveAmount, 1.0f));
	Config.Params.WhiteBalanceKelvin = (std::max)(1000.0f,
		(std::min)(Config.Params.WhiteBalanceKelvin, 40000.0f));
	Config.Params.WhiteBalanceTint = (std::max)(-1.0f, (std::min)(Config.Params.WhiteBalanceTint, 1.0f));
	{
		const auto ClampVec = [](Maho::FVec4& V, float Min, float Max) noexcept
		{
			V.X = (std::max)(Min, (std::min)(V.X, Max));
			V.Y = (std::max)(Min, (std::min)(V.Y, Max));
			V.Z = (std::max)(Min, (std::min)(V.Z, Max));
			V.W = (std::max)(Min, (std::min)(V.W, Max));
		};
		ClampVec(Config.Params.ColorGrading.Saturation, 0.0f, 4.0f);
		ClampVec(Config.Params.ColorGrading.Contrast, 0.0f, 4.0f);
		ClampVec(Config.Params.ColorGrading.Gamma, 1.0e-2f, 8.0f);
		ClampVec(Config.Params.ColorGrading.Gain, 0.0f, 8.0f);
		ClampVec(Config.Params.ColorGrading.Offset, -1.0f, 1.0f);
	}
	Params = Config.Params;
	bColorGradingLutDirty = true;
}

void FPostProcessModule::NormalizeWave3Params(Maho::FPostProcessParams& InOut) const noexcept
{
	// The TSR block: a render scale outside [0.5, 1] would either reconstruct from a quarter of a pixel
	// (aliasing the reconstruction itself) or claim a supersample the caller never rendered; the rejection
	// thresholds are clamped into their documented windows, and `ThinGeometryContrastHigh` is forced ABOVE
	// `...Low` because an inverted window would make the protection a step in the wrong direction.
	InOut.Tsr.RenderScale = (std::max)(Maho::KPostProcessTsrMinRenderScale,
		(std::min)(InOut.Tsr.RenderScale, Maho::KPostProcessTsrMaxRenderScale));
	InOut.Tsr.UpsampleSharpness = (std::max)(0.0f, (std::min)(InOut.Tsr.UpsampleSharpness, 1.0f));
	InOut.Tsr.FlickerLuminanceThreshold = (std::max)(0.0f,
		(std::min)(InOut.Tsr.FlickerLuminanceThreshold, 0.999f));
	InOut.Tsr.ThinGeometryContrastLow = (std::max)(0.0f,
		(std::min)(InOut.Tsr.ThinGeometryContrastLow, 1.0f));
	InOut.Tsr.ThinGeometryContrastHigh = (std::max)(InOut.Tsr.ThinGeometryContrastLow + 1.0e-4f,
		(std::min)(InOut.Tsr.ThinGeometryContrastHigh, 1.0f));
	InOut.Tsr.AntiFlickerStrength = (std::max)(0.0f, (std::min)(InOut.Tsr.AntiFlickerStrength, 1.0f));
	InOut.Tsr.ReprojectionSmoothingStrength = (std::max)(0.0f,
		(std::min)(InOut.Tsr.ReprojectionSmoothingStrength, 1.0f));
	InOut.Tsr.ReprojectionOutlierPixels = (std::max)(0.0f,
		(std::min)(InOut.Tsr.ReprojectionOutlierPixels, 64.0f));

	// The three lens blocks: the sigmas must be positive (a zero sigma is a division by zero in the
	// gaussians), the gain bounds must not be inverted, and the CoC bound must be non-negative.
	InOut.LocalExposure.DetailCompression = (std::max)(0.0f,
		(std::min)(InOut.LocalExposure.DetailCompression, 4.0f));
	InOut.LocalExposure.HighlightTame = (std::max)(0.0f, (std::min)(InOut.LocalExposure.HighlightTame, 4.0f));
	InOut.LocalExposure.ShadowLift = (std::max)(0.0f, (std::min)(InOut.LocalExposure.ShadowLift, 4.0f));
	InOut.LocalExposure.SpatialSigmaPixels = (std::max)(1.0e-3f,
		(std::min)(InOut.LocalExposure.SpatialSigmaPixels, 64.0f));
	InOut.LocalExposure.LuminanceSigma = (std::max)(1.0e-3f,
		(std::min)(InOut.LocalExposure.LuminanceSigma, 16.0f));
	InOut.LocalExposure.MinGain = (std::max)(1.0e-4f, (std::min)(InOut.LocalExposure.MinGain, 16.0f));
	InOut.LocalExposure.MaxGain = (std::max)(InOut.LocalExposure.MinGain,
		(std::min)(InOut.LocalExposure.MaxGain, 16.0f));

	InOut.MotionBlur.ShutterFraction = (std::max)(0.0f,
		(std::min)(InOut.MotionBlur.ShutterFraction, 4.0f));
	InOut.MotionBlur.MaxBlurPixels = (std::max)(0.0f,
		(std::min)(InOut.MotionBlur.MaxBlurPixels, 256.0f));
	InOut.MotionBlur.SampleCount = (std::max)(1u, (std::min)(InOut.MotionBlur.SampleCount,
		Maho::KPostProcessMotionBlurMaxSamples));

	InOut.DepthOfField.FocalLengthMm = (std::max)(1.0e-3f,
		(std::min)(InOut.DepthOfField.FocalLengthMm, 2000.0f));
	InOut.DepthOfField.FStop = (std::max)(1.0e-3f, (std::min)(InOut.DepthOfField.FStop, 128.0f));
	InOut.DepthOfField.FocusDistanceMeters = (std::max)(1.0e-3f,
		(std::min)(InOut.DepthOfField.FocusDistanceMeters, 100000.0f));
	InOut.DepthOfField.SensorHeightMm = (std::max)(1.0e-3f,
		(std::min)(InOut.DepthOfField.SensorHeightMm, 1000.0f));
	InOut.DepthOfField.MaxCoCPixels = (std::max)(0.0f,
		(std::min)(InOut.DepthOfField.MaxCoCPixels, 4096.0f));
	InOut.DepthOfField.AcceptableCoCPixels = (std::max)(1.0e-3f,
		(std::min)(InOut.DepthOfField.AcceptableCoCPixels, 4096.0f));
}

void FPostProcessModule::NormalizeTaaParams(Maho::FPostProcessParams& InOut) const noexcept
{
	// Every TAA field is a real bound, not a cosmetic clamp:
	//   - a weight outside [0, 1] would make the resolve extrapolate (a negative weight ADDS the inverted
	//     history, which is a NaN farm on an HDR image);
	//   - `Min > Max` would invert the speed curve, so the pair is clamped as a PAIR;
	//   - a negative gamma would invert the variance box (`mean + gamma * sigma < mean`), which would clip
	//     everything to the mean and turn the image into a blur.
	InOut.Taa.HistoryWeightMin = (std::max)(0.0f, (std::min)(InOut.Taa.HistoryWeightMin, 1.0f));
	InOut.Taa.HistoryWeightMax = (std::max)(InOut.Taa.HistoryWeightMin,
		(std::min)(InOut.Taa.HistoryWeightMax, 1.0f));
	InOut.Taa.VarianceGamma = (std::max)(0.0f, (std::min)(InOut.Taa.VarianceGamma, 8.0f));
	InOut.Taa.VelocityRejectionScale = (std::max)(0.0f,
		(std::min)(InOut.Taa.VelocityRejectionScale, 8.0f));
	InOut.Taa.DisocclusionDepthThreshold = (std::max)(0.0f,
		(std::min)(InOut.Taa.DisocclusionDepthThreshold, 1.0f));
}

bool FPostProcessModule::ShouldRunTaa(const Maho::FPostProcessFrameDesc& Desc) const noexcept
{
	// THREE conditions, all of them necessary:
	//   - the caller asked for the temporal mode AND left the pass enabled;
	//   - a depth buffer was provided: without it there is neither a reprojection nor a disocclusion
	//     test, and silently running a "TAA" that is really an exponential blur is worse than not running;
	//   - the pass itself exists (a device that could not compile it degrades instead of crashing).
	return Params.AntiAliasingType == Maho::EAntiAliasingType::Taa && Params.Taa.bEnabled
		&& Desc.DepthTexture.IsValid() && TaaPipeline.IsValid();
}

bool FPostProcessModule::ShouldRunTsr(const Maho::FPostProcessFrameDesc& Desc) const noexcept
{
	// The same three conditions as TAA, with TSR's own switch and pipeline. TSR and TAA are MUTUALLY
	// EXCLUSIVE by construction: the AA mode names exactly one of them, so the chain can never run both
	// into the same history pair (which would double-resolve and halve the effective history weight).
	return Params.AntiAliasingType == Maho::EAntiAliasingType::Tsr && Params.Tsr.bEnabled
		&& Desc.DepthTexture.IsValid() && TsrPipeline.IsValid();
}

void FPostProcessModule::RefreshTsrInternalExtent() noexcept
{
	// WAVE 2C: UE 5.6 `ApplyResolutionFraction` is a CEIL, so the low-resolution input covers every
	// full-resolution pixel on odd extents (641x361 at 67% -> 430x242). The previous `+0.5` round could
	// drop the last row/column. 100% still equals the output exactly.
	const Maho::FPostProcessExtent Extent = Maho::PostProcessTsrInternalExtent(Width, Height,
		Params.Tsr.RenderScale);
	TsrInternalWidth  = Extent.Width;
	TsrInternalHeight = Extent.Height;
	Stats.TsrInternalWidth  = TsrInternalWidth;
	Stats.TsrInternalHeight = TsrInternalHeight;
}

FHistoryViewSlot* FPostProcessModule::FindHistoryViewSlot(std::uint32_t ViewId) noexcept
{
	for (FHistoryViewSlot& Slot : HistorySlots)
	{
		if (Slot.bUsed && Slot.ViewId == ViewId)
		{
			return &Slot;
		}
	}
	return nullptr;
}

const FHistoryViewSlot* FPostProcessModule::FindHistoryViewSlot(std::uint32_t ViewId) const noexcept
{
	for (const FHistoryViewSlot& Slot : HistorySlots)
	{
		if (Slot.bUsed && Slot.ViewId == ViewId)
		{
			return &Slot;
		}
	}
	return nullptr;
}

std::uint32_t FPostProcessModule::FindHistoryViewSlotIndex(std::uint32_t ViewId) const noexcept
{
	for (std::uint32_t Index = 0; Index < KHistoryViewSlots; ++Index)
	{
		if (HistorySlots[Index].bUsed && HistorySlots[Index].ViewId == ViewId)
		{
			return Index;
		}
	}
	return KHistoryViewSlots;
}

bool FPostProcessModule::CreateHistoryPair(const char* DebugName,
	Maho::FRHITextureHandle (&OutPair)[2]) noexcept
{
	if (RHI == nullptr || Width == 0u || Height == 0u)
	{
		return false;
	}
	for (std::uint32_t Index = 0; Index < 2u; ++Index)
	{
		// The same `R16G16B16A16_SFloat` shape the Bloom pyramid and the TAA pair use. `TransferSrc` is
		// what lets a test (or a capture) read the resolve back; `Storage` is the resolve target and
		// `Sampled` is how the NEXT frame reads it.
		Maho::FRHITextureDesc History{};
		History.Width     = (std::max)(Width, 1u);
		History.Height    = (std::max)(Height, 1u);
		History.MipLevels = 1;
		History.Format    = Maho::ERHIFormat::R16G16B16A16_SFloat;
		History.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::Storage
			| Maho::ERHITextureUsage::TransferSrc;
		History.Dimension = Maho::ERHITextureDimension::Texture2D;
		History.DebugName = DebugName;
		OutPair[Index] = RHI->CreateTexture(History);
		if (!OutPair[Index].IsValid())
		{
			MAHO_LOG_ERROR("PostProcess", "the {} history texture {} creation failed", DebugName, Index);
			// All-or-nothing: a half-created pair would leave a dangling index.
			for (std::uint32_t Created = 0; Created < 2u; ++Created)
			{
				if (OutPair[Created].IsValid())
				{
					RHI->DestroyTexture(OutPair[Created]);
				}
				OutPair[Created] = {};
			}
			return false;
		}
	}
	return true;
}

void FPostProcessModule::DestroyHistorySlot(FHistoryViewSlot& Slot) noexcept
{
	if (RHI != nullptr)
	{
		for (std::uint32_t Index = 0; Index < 2u; ++Index)
		{
			if (Slot.TaaHistory[Index].IsValid())
			{
				RHI->DestroyTexture(Slot.TaaHistory[Index]);
			}
			if (Slot.TsrHistory[Index].IsValid())
			{
				RHI->DestroyTexture(Slot.TsrHistory[Index]);
			}
		}
	}
	Slot = {};
}

void FPostProcessModule::DestroyAllHistorySlots() noexcept
{
	for (FHistoryViewSlot& Slot : HistorySlots)
	{
		DestroyHistorySlot(Slot);
	}
	ActiveHistorySlot = 0;
}

FHistoryViewSlot* FPostProcessModule::EnsureHistoryViewSlot(std::uint32_t ViewId, bool bNeedTaa,
	bool bNeedTsr) noexcept
{
	if (RHI == nullptr || Width == 0u || Height == 0u)
	{
		return nullptr;
	}

	FHistoryViewSlot* Slot = FindHistoryViewSlot(ViewId);
	if (Slot != nullptr && (Slot->Width != Width || Slot->Height != Height))
	{
		DestroyHistorySlot(*Slot);
		Slot = nullptr;
	}
	if (Slot == nullptr)
	{
		for (FHistoryViewSlot& Candidate : HistorySlots)
		{
			if (!Candidate.bUsed)
			{
				Slot = &Candidate;
				break;
			}
		}
		if (Slot == nullptr)
		{
			// Table full: evict the least-recently-used view. Its textures are destroyed here; a
			// `TrackFrame` rollback sees the snapshot's handles are gone and drops that slot too rather
			// than resurrecting a destroyed handle.
			std::uint64_t Oldest = std::numeric_limits<std::uint64_t>::max();
			for (FHistoryViewSlot& Candidate : HistorySlots)
			{
				if (Candidate.LastUseTick < Oldest)
				{
					Oldest = Candidate.LastUseTick;
					Slot = &Candidate;
				}
			}
			if (Slot != nullptr)
			{
				DestroyHistorySlot(*Slot);
			}
		}
		if (Slot == nullptr)
		{
			return nullptr;
		}
		Slot->bUsed     = true;
		Slot->ViewId    = ViewId;
		Slot->Width     = Width;
		Slot->Height    = Height;
	}

	Slot->LastUseTick = ++HistoryUseCounter;

	if (bNeedTaa && !(Slot->TaaHistory[0].IsValid() && Slot->TaaHistory[1].IsValid()))
	{
		for (std::uint32_t Index = 0; Index < 2u; ++Index)
		{
			if (Slot->TaaHistory[Index].IsValid())
			{
				RHI->DestroyTexture(Slot->TaaHistory[Index]);
			}
			Slot->TaaHistory[Index]      = {};
			Slot->TaaHistoryState[Index] = Maho::ERHITextureState::Undefined;
		}
		if (!CreateHistoryPair("PostProcess.TaaHistory", Slot->TaaHistory))
		{
			Slot->TaaHistoryIndex  = 0;
			Slot->bTaaHistoryValid = false;
			return nullptr;
		}
		Slot->TaaHistoryIndex  = 0;
		Slot->bTaaHistoryValid = false;
	}
	if (bNeedTsr && !(Slot->TsrHistory[0].IsValid() && Slot->TsrHistory[1].IsValid()))
	{
		for (std::uint32_t Index = 0; Index < 2u; ++Index)
		{
			if (Slot->TsrHistory[Index].IsValid())
			{
				RHI->DestroyTexture(Slot->TsrHistory[Index]);
			}
			Slot->TsrHistory[Index]      = {};
			Slot->TsrHistoryState[Index] = Maho::ERHITextureState::Undefined;
		}
		if (!CreateHistoryPair("PostProcess.TsrHistory", Slot->TsrHistory))
		{
			Slot->TsrHistoryIndex  = 0;
			Slot->bTsrHistoryValid = false;
			return nullptr;
		}
		Slot->TsrHistoryIndex  = 0;
		Slot->bTsrHistoryValid = false;
	}
	return Slot;
}

void FPostProcessModule::RejectHistoryFrame(FPostProcessSubmission& Saved) noexcept
{
	if (HistoryEpoch != Saved.HistoryEpoch)
	{
		// The size-dependent resources were recreated during the failed frame, so the snapshot's handles
		// are already dead. Discard the failed frame's allocation as well and restore an EMPTY table.
		DestroyAllHistorySlots();
		Saved.HistorySlots       = {};
		Saved.ActiveHistorySlot  = 0;
		Saved.HistoryUseCounter  = HistoryUseCounter;
		Saved.HistoryEpoch       = HistoryEpoch;
		return;
	}

	FPostProcessSubmission& Current = static_cast<FPostProcessSubmission&>(*this);
	// 1) Destroy every history texture the failed frame created (absent from the snapshot).
	for (const FHistoryViewSlot& Slot : Current.HistorySlots)
	{
		const Maho::FRHITextureHandle Handles[4] = { Slot.TaaHistory[0], Slot.TaaHistory[1],
			Slot.TsrHistory[0], Slot.TsrHistory[1] };
		for (const Maho::FRHITextureHandle Handle : Handles)
		{
			if (Handle.IsValid() && !HistoryStateHasHandle(Saved, Handle) && RHI != nullptr)
			{
				RHI->DestroyTexture(Handle);
			}
		}
	}

	// 2) A snapshotted slot whose textures were evicted by the failed frame cannot be restored; drop it
	//    (and any of its handles that survived) instead of resurrecting a stale handle.
	for (FHistoryViewSlot& Slot : Saved.HistorySlots)
	{
		if (!Slot.bUsed)
		{
			continue;
		}
		const Maho::FRHITextureHandle Handles[4] = { Slot.TaaHistory[0], Slot.TaaHistory[1],
			Slot.TsrHistory[0], Slot.TsrHistory[1] };
		bool bMissing = false;
		for (const Maho::FRHITextureHandle Handle : Handles)
		{
			if (Handle.IsValid() && !HistoryStateHasHandle(Current, Handle))
			{
				bMissing = true;
				break;
			}
		}
		if (!bMissing)
		{
			continue;
		}
		for (const Maho::FRHITextureHandle Handle : Handles)
		{
			if (Handle.IsValid() && HistoryStateHasHandle(Current, Handle) && RHI != nullptr)
			{
				RHI->DestroyTexture(Handle);
			}
		}
		Slot = {};
	}
}

bool FPostProcessModule::EnsureStaticResources()
{
	if (RHI == nullptr || Render == nullptr)
	{
		return false;
	}

	// ── The 1x1 black fallback (a valid descriptor for the tone map when Bloom is off) ────────────
	if (!BlackFallback.IsValid())
	{
		Maho::FRHITextureDesc Desc{};
		Desc.Width     = 1;
		Desc.Height    = 1;
		Desc.MipLevels = 1;
		Desc.Format    = Maho::ERHIFormat::R16G16B16A16_SFloat;
		Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
		Desc.DebugName = "PostProcess.BlackFallback";
		BlackFallback  = RHI->CreateTexture(Desc);
		if (!BlackFallback.IsValid())
		{
			MAHO_LOG_ERROR("PostProcess", "the 1x1 black fallback creation failed");
			return false;
		}
		const std::array<std::byte, 8> ZeroHalf{};
		if (!RHI->UploadTexture(BlackFallback, std::span<const std::byte>(ZeroHalf.data(),
				ZeroHalf.size())))
		{
			MAHO_LOG_ERROR("PostProcess", "the 1x1 black fallback upload failed");
			return false;
		}
	}

	// ── The histogram: 64 uint bins, ZEROED once here and re-zeroed by the adapt pass every frame ──
	if (!HistogramBuffer.IsValid())
	{
		Maho::FRHIBufferDesc Desc{};
		Desc.SizeBytes = Maho::KPostProcessHistogramBins * sizeof(std::uint32_t);
		Desc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst
			| Maho::ERHIBufferUsage::TransferSrc;
		Desc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
		Desc.DebugName = "PostProcess.LuminanceHistogram";
		HistogramBuffer = RHI->CreateBuffer(Desc);
		if (!HistogramBuffer.IsValid())
		{
			MAHO_LOG_ERROR("PostProcess", "the luminance histogram creation failed");
			return false;
		}
		const std::array<std::uint32_t, Maho::KPostProcessHistogramBins> Empty{};
		if (!RHI->UploadBuffer(HistogramBuffer, std::as_bytes(std::span<const std::uint32_t>(
				Empty.data(), Empty.size()))))
		{
			MAHO_LOG_ERROR("PostProcess", "the luminance histogram could not be zeroed");
			return false;
		}
		HistogramState = Maho::ERHIBufferState::ShaderRead;
	}

	// ── The persistent exposure buffer the tone mapper reads (one 16-byte row) ───────────────────
	if (!ExposureBuffer.IsValid())
	{
		Maho::FRHIBufferDesc Desc{};
		Desc.SizeBytes = Maho::PostProcessDetail::KExposureBufferBlockBytes;
		Desc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst
			| Maho::ERHIBufferUsage::TransferSrc;
		Desc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
		Desc.DebugName = "PostProcess.Exposure";
		ExposureBuffer = RHI->CreateBuffer(Desc);
		if (!ExposureBuffer.IsValid())
		{
			MAHO_LOG_ERROR("PostProcess", "the exposure buffer creation failed");
			return false;
		}
		// WAVE 2C: the physical-Bloom prefilter reads the exposure BEFORE the histogram/adaptation pass
		// of the same frame has written it. Seed the row with the reference's initial value (exposure 1,
		// average log 0) so the first frame's threshold is well-defined instead of uninitialised memory.
		const Maho::FPostProcessExposureState InitialExposure{};
		if (!RHI->UploadBuffer(ExposureBuffer, std::as_bytes(
				std::span<const Maho::FPostProcessExposureState>(&InitialExposure, 1))))
		{
			MAHO_LOG_ERROR("PostProcess", "the exposure buffer could not be initialised");
			return false;
		}
		ExposureState = Maho::ERHIBufferState::ShaderRead;
	}

	// ── The parameter ring ────────────────────────────────────────────────────────────────────────
	if (ParamBlocks.empty())
	{
		for (std::size_t Slot = 0; Slot < KPostProcessParamSlots; ++Slot)
		{
			Maho::FRHIBufferDesc Desc{};
			Desc.SizeBytes = KPostProcessParamBytes;
			Desc.Usage     = Maho::ERHIBufferUsage::Uniform | Maho::ERHIBufferUsage::TransferDst;
			Desc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
			Desc.DebugName = "PostProcess.ParamBlock";
			ParamBlocks.push_back(RHI->CreateBuffer(Desc));
			if (!ParamBlocks.back().IsValid())
			{
				MAHO_LOG_ERROR("PostProcess", "parameter slot {} creation failed", Slot);
				return false;
			}
		}
	}

	// ── The TAA parameter ring (a SEPARATE uniform buffer: its own `binding = 0` in its own pipeline) ──
	if (TaaParamBlocks.empty())
	{
		for (std::size_t Slot = 0; Slot < KPostProcessParamSlots; ++Slot)
		{
			Maho::FRHIBufferDesc Desc{};
			Desc.SizeBytes = KPostProcessParamBytes;
			Desc.Usage     = Maho::ERHIBufferUsage::Uniform | Maho::ERHIBufferUsage::TransferDst;
			Desc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
			Desc.DebugName = "PostProcess.TaaParamBlock";
			TaaParamBlocks.push_back(RHI->CreateBuffer(Desc));
			if (!TaaParamBlocks.back().IsValid())
			{
				MAHO_LOG_ERROR("PostProcess", "TAA parameter slot {} creation failed", Slot);
				return false;
			}
		}
	}

	// ── The TSR parameter ring (its own `binding = 0`, its own pipeline, a SEPARATE block) ───────────
	if (TsrParamBlocks.empty())
	{
		for (std::size_t Slot = 0; Slot < KPostProcessParamSlots; ++Slot)
		{
			Maho::FRHIBufferDesc Desc{};
			Desc.SizeBytes = KPostProcessParamBytes;
			Desc.Usage     = Maho::ERHIBufferUsage::Uniform | Maho::ERHIBufferUsage::TransferDst;
			Desc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
			Desc.DebugName = "PostProcess.TsrParamBlock";
			TsrParamBlocks.push_back(RHI->CreateBuffer(Desc));
			if (!TsrParamBlocks.back().IsValid())
			{
				MAHO_LOG_ERROR("PostProcess", "TSR parameter slot {} creation failed", Slot);
				return false;
			}
		}
	}

	// ── The WAVE 2C parameter rings (three appended blocks, same stride / slot count) ────────────
	const auto CreateRing = [this](std::vector<Maho::FRHIBufferHandle>& Pool, const char* DebugName) -> bool
	{
		if (!Pool.empty())
		{
			return true;
		}
		for (std::size_t Slot = 0; Slot < KPostProcessParamSlots; ++Slot)
		{
			Maho::FRHIBufferDesc Desc{};
			Desc.SizeBytes = KPostProcessParamBytes;
			Desc.Usage     = Maho::ERHIBufferUsage::Uniform | Maho::ERHIBufferUsage::TransferDst;
			Desc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
			Desc.DebugName = DebugName;
			Pool.push_back(RHI->CreateBuffer(Desc));
			if (!Pool.back().IsValid())
			{
				MAHO_LOG_ERROR("PostProcess", "parameter slot {} creation failed ({})", Slot, DebugName);
				return false;
			}
		}
		return true;
	};
	if (!CreateRing(BloomAdvancedParamBlocks, "PostProcess.BloomAdvancedParamBlock")
		|| !CreateRing(ExposureAdvancedParamBlocks, "PostProcess.ExposureAdvancedParamBlock")
		|| !CreateRing(ColorGradingParamBlocks, "PostProcess.ColorGradingParamBlock"))
	{
		return false;
	}

	// ── The WAVE 2C persistent 32^3 color-grading LUT (3D RGBA16F, sampled + storage) ──────────────
	if (!ColorGradingLut.IsValid())
	{
		Maho::FRHITextureDesc Lut{};
		Lut.Width     = 32;
		Lut.Height    = 32;
		Lut.Depth     = 32;
		Lut.MipLevels = 1;
		Lut.Format    = Maho::ERHIFormat::R16G16B16A16_SFloat;
		Lut.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::Storage;
		Lut.Dimension = Maho::ERHITextureDimension::Texture3D;
		Lut.DebugName = "PostProcess.ColorGradingLut";
		ColorGradingLut = RHI->CreateTexture(Lut);
		if (!ColorGradingLut.IsValid())
		{
			MAHO_LOG_ERROR("PostProcess", "the 32x32x32 color-grading LUT creation failed");
			return false;
		}
		ColorGradingLutState   = Maho::ERHITextureState::Undefined;
		bColorGradingLutValid  = false;
		bColorGradingLutDirty  = true;
	}

	// ── The compute kernels (precompiled programs from `ShaderLibrary.bin`, acquired BY ID) ──────────
	Maho::IShaderProgramLibrary* ShaderLib = Maho::GetShaderProgramLibrary();
	if (ShaderLib == nullptr)
	{
		MAHO_LOG_ERROR("PostProcess",
			"the bloom / exposure / TSR kernels cannot be acquired: no IShaderProgramLibrary is "
			"installed");
		return false;
	}
	const auto Compile = [this, ShaderLib](const Maho::FProgramId& ProgramId, const char* DebugName,
								std::uint32_t UniformBindingCount, std::uint32_t SampledCount,
								std::uint32_t StorageBufferCount, std::uint32_t StorageImageCount,
								std::uint32_t PushConstantBytes)
		-> Maho::FRHIComputePipelineHandle
	{
		std::vector<std::uint32_t> Spirv;
		std::string                Diagnostic;
		if (!ShaderLib->AcquireProgramForDevice(ProgramId, Maho::EShaderStageType::Compute, {}, Spirv,
				nullptr, &Diagnostic)
			|| Spirv.empty())
		{
			MAHO_LOG_ERROR("PostProcess",
				"the {} kernel could not be acquired from `ShaderLibrary.bin`: {}", DebugName,
				Diagnostic);
			return {};
		}
		Maho::FRHIComputePipelineDesc Desc{};
		Desc.ComputeSpirv               = Spirv;
		Desc.PushConstantBytes          = PushConstantBytes;
		// The eleven pre-WAVE-2C kernels declare ONE `set 0` uniform slot (`binding 0`), whichever of the
		// four generated blocks it declares; the WAVE 2C pipelines that read `uPost` plus an appended
		// block declare TWO (`KPostProcessAdvancedUniformBindingCount`), which is a parameter of this
		// lambda so the compile call states it explicitly.
		Desc.UniformBindingCount        = UniformBindingCount;
		Desc.SampledTextureBindingCount = SampledCount;
		Desc.StorageBufferBindingCount  = StorageBufferCount;
		Desc.StorageImageBindingCount   = StorageImageCount;
		Desc.DebugName                  = DebugName;
		const Maho::FRHIComputePipelineHandle Pipeline = Render->GetOrCreateComputePipeline(Desc);
		if (!Pipeline.IsValid())
		{
			MAHO_LOG_ERROR("PostProcess", "the {} pipeline creation failed", DebugName);
		}
		return Pipeline;
	};

	if (!PrefilterPipeline.IsValid())
	{
		PrefilterPipeline = Compile(KBloomPrefilterProgram, "PostProcess.BloomPrefilter",
			Maho::KPostProcessUniformBindingCount, 1u, 0u, 1u, 0u);
		if (!PrefilterPipeline.IsValid())
		{
			return false;
		}
	}
	if (!DownsamplePipeline.IsValid())
	{
		DownsamplePipeline = Compile(KBloomDownsampleProgram, "PostProcess.BloomDownsample",
			Maho::KPostProcessUniformBindingCount, 1u, 0u, 1u, 0u);
		if (!DownsamplePipeline.IsValid())
		{
			return false;
		}
	}
	if (!UpsamplePipeline.IsValid())
	{
		UpsamplePipeline = Compile(KBloomUpsampleProgram, "PostProcess.BloomUpsample",
			Maho::KPostProcessUniformBindingCount, 2u, 0u, 1u,
			Maho::KUpsamplePushConstantBytes);
		if (!UpsamplePipeline.IsValid())
		{
			return false;
		}
	}
	if (!HistogramPipeline.IsValid())
	{
		HistogramPipeline = Compile(KHistogramProgram, "PostProcess.LumHistogram",
			Maho::KPostProcessUniformBindingCount, 1u,
			Maho::KPostProcessHistogramStorageBufferCount, 0u, 0u);
		if (!HistogramPipeline.IsValid())
		{
			return false;
		}
	}
	if (!AdaptPipeline.IsValid())
	{
		AdaptPipeline = Compile(KExposureAdaptProgram, "PostProcess.ExposureAdapt",
			Maho::KPostProcessUniformBindingCount, 0u,
			Maho::KPostProcessAdaptStorageBufferCount, 0u, 0u);
		if (!AdaptPipeline.IsValid())
		{
			return false;
		}
	}
	// The TAA resolve: 4 sampled textures (scene / depth / velocity / history), ONE storage image (the
	// other half of the ping-pong pair, at `binding = 20` -- the storage-IMAGE group, never `16..19`).
	if (!TaaPipeline.IsValid())
	{
		TaaPipeline = Compile(KTaaProgram, "PostProcess.Taa", Maho::KPostProcessUniformBindingCount,
			4u, 0u, 1u, 0u);
		if (!TaaPipeline.IsValid())
		{
			return false;
		}
	}
	// The TSR resolve (W3.1): the SAME Set 0 shape as the TAA resolve -- four sampled textures (the
	// low-res internal colour / depth / velocity / history) and ONE storage image at `binding = 20`.
	if (!TsrPipeline.IsValid())
	{
		TsrPipeline = Compile(KTsrProgram, "PostProcess.Tsr", Maho::KPostProcessUniformBindingCount,
			4u, 0u, 1u, 0u);
		if (!TsrPipeline.IsValid())
		{
			return false;
		}
	}
	// WAVE 2C compute pipelines: the physical Bloom (uPost + uBloomAdv, one readonly exposure SSBO),
	// the UE histogram / adaptation (uPost + uExpAdv) and the LUT bake (ColorGradingBlock only).
	if (!PrefilterPhysicalPipeline.IsValid())
	{
		PrefilterPhysicalPipeline = Compile(KBloomPrefilterPhysicalProgram,
			"PostProcess.BloomPrefilterPhysical", Maho::KPostProcessAdvancedUniformBindingCount, 1u, 1u,
			1u, 0u);
		if (!PrefilterPhysicalPipeline.IsValid())
		{
			return false;
		}
	}
	if (!UpsamplePhysicalPipeline.IsValid())
	{
		UpsamplePhysicalPipeline = Compile(KBloomUpsamplePhysicalProgram,
			"PostProcess.BloomUpsamplePhysical", Maho::KPostProcessAdvancedUniformBindingCount, 2u, 0u,
			1u, 0u);
		if (!UpsamplePhysicalPipeline.IsValid())
		{
			return false;
		}
	}
	if (!HistogramUePipeline.IsValid())
	{
		HistogramUePipeline = Compile(KHistogramUeProgram, "PostProcess.HistogramUe",
			Maho::KPostProcessAdvancedUniformBindingCount, 1u,
			Maho::KPostProcessHistogramStorageBufferCount, 0u, 0u);
		if (!HistogramUePipeline.IsValid())
		{
			return false;
		}
	}
	if (!AdaptUePipeline.IsValid())
	{
		AdaptUePipeline = Compile(KExposureAdaptUeProgram, "PostProcess.ExposureAdaptUe",
			Maho::KPostProcessAdvancedUniformBindingCount, 0u,
			Maho::KPostProcessAdaptStorageBufferCount, 0u, 0u);
		if (!AdaptUePipeline.IsValid())
		{
			return false;
		}
	}
	if (!CombineLutPipeline.IsValid())
	{
		CombineLutPipeline = Compile(KCombineLutProgram, "PostProcess.CombineLut",
			Maho::KPostProcessUniformBindingCount, 0u, 0u, 1u, 0u);
		if (!CombineLutPipeline.IsValid())
		{
			return false;
		}
	}
	return true;
}

Maho::FRHITextureDesc MakeBloomDesc(std::uint32_t InWidth, std::uint32_t InHeight,
	const char* DebugName)
{
	Maho::FRHITextureDesc Desc{};
	Desc.Width     = (std::max)(InWidth, 1u);
	Desc.Height    = (std::max)(InHeight, 1u);
	Desc.MipLevels = 1;
	Desc.Format    = Maho::ERHIFormat::R16G16B16A16_SFloat;
	Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::Storage;
	Desc.Dimension = Maho::ERHITextureDimension::Texture2D;
	Desc.DebugName = DebugName;
	return Desc;
}

void FPostProcessModule::ReleaseSizeDependent(Maho::IRHI& Rhi)
{
	// The temporal history pairs are size-dependent as well: a resize invalidates every texel of EVERY
	// view's history, so all slots are destroyed here and re-created (and re-initialised by the reset
	// path) on the next frame. The epoch bump lets a `TrackFrame` rollback tell that a snapshot's handles
	// predate this wipe and must not be restored.
	DestroyAllHistorySlots();
	++HistoryEpoch;
	TsrInternalWidth  = 0;
	TsrInternalHeight = 0;
	// WAVE 2C: a resize invalidates the LUT bake cache. The 32^3 texture itself is fixed-size and is
	// kept, but the next LUT-path frame rebakes it once (the contract the task set for Resize).
	bColorGradingLutDirty = true;
	bColorGradingLutValid = false;

	for (std::uint32_t Mip = 0; Mip < Maho::KBloomMipCount; ++Mip)
	{
		if (BloomDown[Mip].IsValid())
		{
			Rhi.DestroyTexture(BloomDown[Mip]);
		}
		BloomDown[Mip] = {};
		bBloomDownRead[Mip] = false;
		BloomWidth[Mip]     = 0;
		BloomHeight[Mip]    = 0;
	}
	for (std::uint32_t Mip = 0; Mip < KUpsampleMipCount; ++Mip)
	{
		if (BloomUp[Mip].IsValid())
		{
			Rhi.DestroyTexture(BloomUp[Mip]);
		}
		BloomUp[Mip] = {};
		bBloomUpRead[Mip] = false;
	}
	if (LdrIntermediate.IsValid())
	{
		Rhi.DestroyTexture(LdrIntermediate);
	}
	LdrIntermediate   = {};
	IntermediateState = Maho::ERHITextureState::Undefined;
}

bool FPostProcessModule::EnsureGpuResources(std::uint32_t InWidth, std::uint32_t InHeight)
{
	if (RHI == nullptr || Render == nullptr)
	{
		return false;
	}
	if (InWidth == 0u || InHeight == 0u)
	{
		if (Width == 0u || Height == 0u)
		{
			return false;
		}
		InWidth  = Width;
		InHeight = Height;
	}

	if (!EnsureStaticResources())
	{
		return false;
	}

	if (InWidth == Width && InHeight == Height && BloomDown[0].IsValid())
	{
		return true;
	}

	// A resize re-creates every size-dependent texture. Documented contract: call it at a frame
	// boundary, the same contract every texture-creating render API has.
	if (RHI != nullptr)
	{
		ReleaseSizeDependent(*RHI);
	}
	Width  = InWidth;
	Height = InHeight;

	std::uint32_t LevelWidth  = (std::max)(Width / 2u, 1u);
	std::uint32_t LevelHeight = (std::max)(Height / 2u, 1u);
	for (std::uint32_t Mip = 0; Mip < Maho::KBloomMipCount; ++Mip)
	{
		BloomWidth[Mip]  = LevelWidth;
		BloomHeight[Mip] = LevelHeight;
		BloomDown[Mip]   = RHI->CreateTexture(MakeBloomDesc(LevelWidth, LevelHeight,
			"PostProcess.BloomDown"));
		if (!BloomDown[Mip].IsValid())
		{
			MAHO_LOG_ERROR("PostProcess", "the Bloom downsample level {} creation failed", Mip);
			ReleaseSizeDependent(*RHI);
			return false;
		}
		if (Mip < KUpsampleMipCount)
		{
			BloomUp[Mip] = RHI->CreateTexture(MakeBloomDesc(LevelWidth, LevelHeight,
				"PostProcess.BloomUp"));
			if (!BloomUp[Mip].IsValid())
			{
				MAHO_LOG_ERROR("PostProcess", "the Bloom upsample level {} creation failed", Mip);
				ReleaseSizeDependent(*RHI);
				return false;
			}
		}
		LevelWidth  = (std::max)(LevelWidth / 2u, 1u);
		LevelHeight = (std::max)(LevelHeight / 2u, 1u);
	}

	Maho::FRHITextureDesc Intermediate{};
	Intermediate.Width     = Width;
	Intermediate.Height    = Height;
	Intermediate.MipLevels = 1;
	Intermediate.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
	Intermediate.Usage     = Maho::ERHITextureUsage::ColorAttachment
		| Maho::ERHITextureUsage::Sampled;
	Intermediate.DebugName = "PostProcess.LdrIntermediate";
	LdrIntermediate = RHI->CreateTexture(Intermediate);
	if (!LdrIntermediate.IsValid())
	{
		MAHO_LOG_ERROR("PostProcess", "the graded-LDR intermediate creation failed");
		ReleaseSizeDependent(*RHI);
		return false;
	}

	// ── The default view's TAA history pair (`R16G16B16A16_SFloat`, the SAME format as the HDR scene) ─
	//
	// Created eagerly (not lazily on the first TAA frame) so `ShouldRunTaa` never has to guess whether the
	// pass CAN run: two window-sized RGBA16 images are a rounding error next to the Bloom pyramid this
	// function already allocates, and a lazy path would silently disable TAA on its very first frame --
	// the one frame that has to initialise the history. Every other `HistoryViewId` (and every TSR pair,
	// including view 0's) is allocated on first use by `EnsureHistoryViewSlot`, so a single-view project
	// pays exactly what it paid before the per-view isolation existed.
	if (EnsureHistoryViewSlot(0u, true, false) == nullptr)
	{
		MAHO_LOG_ERROR("PostProcess", "the default TAA history pair creation failed");
		ReleaseSizeDependent(*RHI);
		return false;
	}

	Stats.BloomMipCount = Maho::KBloomMipCount;
	Stats.HistogramBins = Maho::KPostProcessHistogramBins;
	MAHO_LOG_INFO("PostProcess",
		"GPU resources fitted to {}x{} (Bloom {}x{} .. {}x{}, temporal history keyed by HistoryViewId "
		"with up to {} view slots, TSR internal {}x{})",
		Width, Height, BloomWidth[0], BloomHeight[0], BloomWidth[Maho::KBloomMipCount - 1u],
		BloomHeight[Maho::KBloomMipCount - 1u], KHistoryViewSlots, TsrInternalWidth, TsrInternalHeight);
	return true;
}

bool FPostProcessModule::Initialize(const Maho::FPostProcessConfig& InConfig)
{
	if (bInitialized)
	{
		return true;
	}
	// The host creates its DEVICE after the module batch is installed, so this is where an `IRHI` /
	// `IRenderService` that appeared in the meantime is picked up.
	RebindOptionalServices();
	if (RHI == nullptr || Render == nullptr)
	{
		MAHO_LOG_ERROR("PostProcess",
			"Initialize needs an IRHI and an IRenderService (the CPU reference needs neither)");
		return false;
	}

	NormalizeConfig(InConfig);
	bExposureNeedsInit = true;
	bFrameValid        = false;
	bColorGradingLutDirty = true;
	bColorGradingLutValid = false;
	ColorGradingLutState  = Maho::ERHITextureState::Undefined;
	Stats              = Maho::FPostProcessStats{};
	ParamCursor        = 0;
	HistogramState     = Maho::ERHIBufferState::Undefined;
	ExposureState      = Maho::ERHIBufferState::Undefined;
	Width              = 0;
	Height             = 0;

	if (!EnsureGpuResources(InConfig.InitialWidth, InConfig.InitialHeight))
	{
		ReleaseGpuResources(*RHI);
		return false;
	}
	bInitialized = true;

	MAHO_LOG_INFO("PostProcess",
		"GPU initialized: {}x{} -> Bloom pyramid {} levels + {}x{} log histogram + persistent exposure "
		"buffer + FXAA 3.11 + TAA (double {}x{} R16G16B16A16_SFloat history)",
		Width, Height, Maho::KBloomMipCount, Maho::KPostProcessHistogramBins,
		Maho::KPostProcessHistogramBins, Width, Height);
	return true;
}

void FPostProcessModule::ReleaseGpuResources(Maho::IRHI& Rhi)
{
	// IDEMPOTENT: every handle is checked, destroyed once and cleared, so the feature's
	// `ReleaseResources` and this module's `Shutdown` can both call it in either order.
	ReleaseSizeDependent(Rhi);

	if (BlackFallback.IsValid())
	{
		Rhi.DestroyTexture(BlackFallback);
	}
	BlackFallback = {};

	for (Maho::FRHIBufferHandle& Block : ParamBlocks)
	{
		if (Block.IsValid())
		{
			Rhi.DestroyBuffer(Block);
		}
		Block = {};
	}
	ParamBlocks.clear();
	for (Maho::FRHIBufferHandle& Block : TaaParamBlocks)
	{
		if (Block.IsValid())
		{
			Rhi.DestroyBuffer(Block);
		}
		Block = {};
	}
	TaaParamBlocks.clear();
	if (TsrParamBlocks.size() > 0u)
	{
		for (Maho::FRHIBufferHandle& Block : TsrParamBlocks)
		{
			if (Block.IsValid())
			{
				Rhi.DestroyBuffer(Block);
			}
			Block = {};
		}
	}
	TsrParamBlocks.clear();
	for (std::vector<Maho::FRHIBufferHandle>* Ring : { &BloomAdvancedParamBlocks,
			 &ExposureAdvancedParamBlocks, &ColorGradingParamBlocks })
	{
		for (Maho::FRHIBufferHandle& Block : *Ring)
		{
			if (Block.IsValid())
			{
				Rhi.DestroyBuffer(Block);
			}
			Block = {};
		}
		Ring->clear();
	}
	if (ColorGradingLut.IsValid())
	{
		Rhi.DestroyTexture(ColorGradingLut);
	}
	ColorGradingLut = {};
	ColorGradingLutState = Maho::ERHITextureState::Undefined;
	bColorGradingLutValid = false;
	bColorGradingLutDirty = true;
	if (HistogramBuffer.IsValid())
	{
		Rhi.DestroyBuffer(HistogramBuffer);
	}
	HistogramBuffer = {};
	if (ExposureBuffer.IsValid())
	{
		Rhi.DestroyBuffer(ExposureBuffer);
	}
	ExposureBuffer = {};

	// The compute / graphics pipelines came out of the RENDERER's PSO cache
	// (`GetOrCreate*Pipeline`), so they are NOT destroyed here: the renderer owns them and releases
	// them in its own shutdown. Clearing the handles keeps this module from binding a stale one.
	PrefilterPipeline  = {};
	DownsamplePipeline = {};
	UpsamplePipeline   = {};
	HistogramPipeline  = {};
	AdaptPipeline      = {};
	PrefilterPhysicalPipeline  = {};
	UpsamplePhysicalPipeline   = {};
	HistogramUePipeline        = {};
	AdaptUePipeline            = {};
	CombineLutPipeline         = {};
	TaaPipeline        = {};
	TsrPipeline        = {};
	for (FFullscreenPipeline& Variant : ToneMapVariants)
	{
		Variant = FFullscreenPipeline{};
	}
	for (FFullscreenPipeline& Variant : ToneMapLutVariants)
	{
		Variant = FFullscreenPipeline{};
	}
	for (FFullscreenPipeline& Variant : FxaaVariants)
	{
		Variant = FFullscreenPipeline{};
	}

	Stats             = Maho::FPostProcessStats{};
	HistogramState    = Maho::ERHIBufferState::Undefined;
	ExposureState     = Maho::ERHIBufferState::Undefined;
	IntermediateState = Maho::ERHITextureState::Undefined;
	Width             = 0;
	Height            = 0;
	ParamCursor       = 0;
	bFrameValid       = false;
	bInitialized      = false;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The uniform block
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FPostProcessModule::FillGpuParams(const Maho::FPostProcessFrameDesc& Desc,
	Maho::FPostProcessGpuParams& Out) const noexcept
{
	const float ViewWidth  = static_cast<float>((std::max)(Width, 1u));
	const float ViewHeight = static_cast<float>((std::max)(Height, 1u));
	const Maho::FVec3 WhiteBalance =
		Maho::PostProcessDetail::WhiteBalance(Params.WhiteBalanceKelvin, Params.WhiteBalanceTint);

	Out.Bloom = Maho::FVec4{ Params.BloomThreshold, Params.BloomKnee,
		Params.bEnableBloom ? Params.BloomIntensity : 0.0f, Params.BloomRadius };
	Out.Exposure = Maho::FVec4{ Params.bAutoExposure ? 1.0f : 0.0f, Params.MinLogLuminance,
		Params.MaxLogLuminance, static_cast<float>(Maho::KPostProcessHistogramBins) };
	Out.Adaptation = Maho::FVec4{ Params.LowPercent, Params.HighPercent, Params.AdaptSpeedUp,
		Params.AdaptSpeedDown };
	Out.Timing = Maho::FVec4{ (std::max)(Desc.DeltaTimeSeconds, 0.0f),
		bExposureNeedsInit ? 1.0f : 0.0f, Params.ManualEV100, Params.ExposureCompensation };
	Out.Tone = Maho::FVec4{ static_cast<float>(static_cast<std::uint32_t>(Params.ToneMapper)),
		Params.WhitePoint, Params.Contrast, Params.Saturation };
	Out.WhiteBalance = Maho::FVec4{ WhiteBalance, Params.VignetteIntensity };
	Out.Lift         = Maho::FVec4{ Params.Lift, Params.VignetteStart };
	Out.Gamma        = Maho::FVec4{ Params.Gamma, Params.DitherStrength };
	Out.Gain         = Maho::FVec4{ Params.Gain, Params.FxaaSubpixel };
	Out.Post = Maho::FVec4{ Params.bEnableFxaa ? 1.0f : 0.0f, Params.FxaaEdgeThreshold,
		Params.FxaaEdgeThresholdMin, 0.0f };
	Out.Viewport = Maho::FVec4{ ViewWidth, ViewHeight, 1.0f / ViewWidth, 1.0f / ViewHeight };
	// `z` / `w` are the Gap #3 auto-exposure EV100 window, in the exposure domain the shader clamps in
	// (`exposure = 2^-EV100`). `Normalize` has already guaranteed `MinEV100 <= MaxEV100`, and the
	// `exp2` is evaluated on the CPU so the shader never has to trust an exponent from a uniform.
	const float EvMin = (std::min)(Params.MinEV100, Params.MaxEV100);
	const float EvMax = (std::max)(Params.MinEV100, Params.MaxEV100);
	Out.Misc     = Maho::FVec4{ static_cast<float>(Maho::KBloomMipCount), Params.KeyValue,
		std::exp2(-EvMax), std::exp2(-EvMin) };
	// W2B.4d: the UE 5.6 film curve. The values are clamped HERE as well as in `NormalizeConfig`, because
	// `SetParams` is a plain value copy by contract and these five numbers go straight into a `log10` /
	// `exp` chain: a `FilmToe == 1` would make `ToeScale == 0` and divide by zero, and a negative slope
	// would invert the whole image. `z` is the ARM flag, so a caller that never enables the curve uploads
	// the same neutral block it always did (the shader branches on it and returns the colour untouched).
	Out.Film = Maho::FVec4{ (std::max)(Params.FilmSlope, 1.0e-3f),
		(std::max)(0.0f, (std::min)(Params.FilmToe, 1.0f)),
		(std::max)(0.0f, (std::min)(Params.FilmShoulder, 1.0f)),
		(std::max)(0.0f, (std::min)(Params.FilmBlackClip, 1.0f)) };
	Out.FilmExtra = Maho::FVec4{ (std::max)(0.0f, (std::min)(Params.FilmWhiteClip, 1.0f)),
		Params.bEnableFilmCurve ? 1.0f : 0.0f, 0.0f, 0.0f };
}

void FPostProcessModule::FillTaaGpuParams(const Maho::FPostProcessFrameDesc& Desc, bool bReset,
	Maho::FTaaGpuParams& Out) const noexcept
{
	// `SetParams` does not re-run `NormalizeConfig` (it is a plain value copy by contract), so the block is
	// clamped AGAIN here: the five numbers go straight into a shader, and a negative gamma or an inverted
	// min/max pair would turn the resolve into a blur / a NaN farm on an HDR image. The clamp is the same
	// one `NormalizeTaaParams` applies, so a host that sets the params twice cannot observe two behaviours.
	const float WeightMin  = (std::max)(0.0f, (std::min)(Params.Taa.HistoryWeightMin, 1.0f));
	const float WeightMax  = (std::max)(WeightMin, (std::min)(Params.Taa.HistoryWeightMax, 1.0f));
	const float Gamma      = (std::max)(0.0f, (std::min)(Params.Taa.VarianceGamma, 8.0f));
	const float SpeedScale = (std::max)(0.0f, (std::min)(Params.Taa.VelocityRejectionScale, 8.0f));
	const float DepthThreshold = (std::max)(0.0f,
		(std::min)(Params.Taa.DisocclusionDepthThreshold, 1.0f));

	Out.CurrInvViewProj = Desc.CurrInvViewProj;
	Out.PrevViewProj    = Desc.PrevViewProj;
	Out.Jitter          = Maho::FVec4{ Desc.JitterPixels.X, Desc.JitterPixels.Y, Desc.PrevJitterPixels.X,
		Desc.PrevJitterPixels.Y };
	Out.Weights         = Maho::FVec4{ WeightMin, WeightMax, Gamma, SpeedScale };
	Out.Misc            = Maho::FVec4{ DepthThreshold, bReset ? 1.0f : 0.0f,
		Desc.VelocityTexture.IsValid() ? 1.0f : 0.0f, 0.0f };
}

void FPostProcessModule::FillTsrGpuParams(const Maho::FPostProcessFrameDesc& Desc, bool bReset,
	Maho::FTsrGpuParams& Out) const noexcept
{
	// The SAME re-clamping `FillTaaGpuParams` performs, for the same reason: `SetParams` is a plain value
	// copy by contract, so the numbers are sanitized again on the way into a shader. A negative gamma or an
	// inverted thin-geometry window here would turn the resolve into a blur or a step in the wrong direction.
	const float WeightMin  = (std::max)(0.0f, (std::min)(Params.Taa.HistoryWeightMin, 1.0f));
	const float WeightMax  = (std::max)(WeightMin, (std::min)(Params.Taa.HistoryWeightMax, 1.0f));
	const float Gamma      = (std::max)(0.0f, (std::min)(Params.Taa.VarianceGamma, 8.0f));
	const float SpeedScale = (std::max)(0.0f, (std::min)(Params.Taa.VelocityRejectionScale, 8.0f));
	const float DepthThreshold = (std::max)(0.0f,
		(std::min)(Params.Taa.DisocclusionDepthThreshold, 1.0f));

	const float FlickerThreshold = (std::max)(0.0f,
		(std::min)(Params.Tsr.FlickerLuminanceThreshold, 0.999f));
	const float ThinLow = (std::max)(0.0f, (std::min)(Params.Tsr.ThinGeometryContrastLow, 1.0f));
	const float ThinHigh = (std::max)(ThinLow + 1.0e-4f,
		(std::min)(Params.Tsr.ThinGeometryContrastHigh, 1.0f));
	const float Strength = (std::max)(0.0f, (std::min)(Params.Tsr.AntiFlickerStrength, 1.0f));
	const float Smoothing = (std::max)(0.0f,
		(std::min)(Params.Tsr.ReprojectionSmoothingStrength, 1.0f));
	const float Outlier = (std::max)(0.0f, (std::min)(Params.Tsr.ReprojectionOutlierPixels, 64.0f));
	const float Sharpness = (std::max)(0.0f, (std::min)(Params.Tsr.UpsampleSharpness, 1.0f));

	// The internal extent the shader reconstructs FROM: the frame's own declaration wins (a host that
	// rendered at a custom scale says so), otherwise the module's `RenderScale` derivation is used.
	const std::uint32_t InternalWidth  = (Desc.TsrInternalWidth != 0u) ? Desc.TsrInternalWidth
																	  : TsrInternalWidth;
	const std::uint32_t InternalHeight = (Desc.TsrInternalHeight != 0u) ? Desc.TsrInternalHeight
																	   : TsrInternalHeight;
	const bool bHasInternal = Desc.TsrInternalColor.IsValid();

	Out.CurrInvViewProj = Desc.CurrInvViewProj;
	Out.PrevViewProj    = Desc.PrevViewProj;
	Out.Jitter          = Maho::FVec4{ Desc.JitterPixels.X, Desc.JitterPixels.Y, Desc.PrevJitterPixels.X,
		Desc.PrevJitterPixels.Y };
	Out.Weights         = Maho::FVec4{ WeightMin, WeightMax, Gamma, SpeedScale };
	Out.Shading         = Maho::FVec4{ FlickerThreshold, ThinLow, ThinHigh, Strength };
	Out.Reprojection    = Maho::FVec4{ Smoothing, Outlier,
		(Params.Tsr.bSmoothReprojectionField && Desc.VelocityTexture.IsValid()) ? 1.0f : 0.0f,
		bReset ? 1.0f : 0.0f };
	Out.Upscale         = Maho::FVec4{ Sharpness, bHasInternal ? 1.0f : 0.0f,
		static_cast<float>(InternalWidth), static_cast<float>(InternalHeight) };
	Out.Misc            = Maho::FVec4{ DepthThreshold,
		Desc.VelocityTexture.IsValid() ? 1.0f : 0.0f,
		Params.Tsr.bEnableShadingRejection ? 1.0f : 0.0f, 0.0f };
}

void FPostProcessModule::FillBloomAdvancedParams(Maho::FBloomAdvancedGpuParams& Out) const noexcept
{
	// `z` = physical Bloom armed. The master `bEnableBloom` still gates the passes, so a frame with
	// Bloom switched off must not take the energy-conserving split either -- otherwise the tone map
	// would darken the scene by `(1 - f)` with a black Bloom texture.
	Out.Control = Maho::FVec4{ (std::max)(0.0f, (std::min)(Params.BloomScatter, 1.0f)),
		(std::max)(0.0f, (std::min)(Params.BloomIntensity, 1.0f)),
		(Params.bEnablePhysicalBloom && Params.bEnableBloom) ? 1.0f : 0.0f,
		Params.bBloomExposureThreshold ? 1.0f : 0.0f };
	Out.Reserved = Maho::FVec4{ 0.0f, 0.0f, 0.0f, 0.0f };
}

void FPostProcessModule::FillExposureAdvancedParams(bool bForceTarget,
	Maho::FExposureAdvancedGpuParams& Out) const noexcept
{
	const float StartDistance = (std::max)(0.0f, (std::min)(Params.EyeAdaptationStartDistance, 100.0f));
	const float SpeedUp = (std::max)(0.0f, Params.AdaptSpeedUp);
	const float SpeedDown = (std::max)(0.0f, Params.AdaptSpeedDown);
	Out.Adapt = Maho::FVec4{ Maho::PostProcessDetail::UeEyeAdaptationM(SpeedUp, StartDistance),
		Maho::PostProcessDetail::UeEyeAdaptationM(SpeedDown, StartDistance), StartDistance,
		(std::max)(0.0f, (std::min)(Params.BlackHistogramBucketInfluence, 1.0f)) };
	Out.Misc = Maho::FVec4{ bForceTarget ? 1.0f : 0.0f,
		Params.bUseUeEyeAdaptation ? 1.0f : 0.0f, 0.0f, 0.0f };
}

void FPostProcessModule::FillColorGradingParams(Maho::FColorGradingGpuParams& Out) const noexcept
{
	const auto ClampVec = [](const Maho::FVec4& V, float Min, float Max) noexcept
	{
		return Maho::FVec4{ (std::max)(Min, (std::min)(V.X, Max)), (std::max)(Min, (std::min)(V.Y, Max)),
			(std::max)(Min, (std::min)(V.Z, Max)), (std::max)(Min, (std::min)(V.W, Max)) };
	};
	Out.WhiteBalance = Maho::FVec4{ (std::max)(1000.0f, (std::min)(Params.WhiteBalanceKelvin, 40000.0f)),
		(std::max)(-1.0f, (std::min)(Params.WhiteBalanceTint, 1.0f)), 1.0f, 0.0f };
	Out.Saturation = ClampVec(Params.ColorGrading.Saturation, 0.0f, 4.0f);
	Out.Contrast   = ClampVec(Params.ColorGrading.Contrast, 0.0f, 4.0f);
	Out.Gamma      = ClampVec(Params.ColorGrading.Gamma, 1.0e-2f, 8.0f);
	Out.Gain       = ClampVec(Params.ColorGrading.Gain, 0.0f, 8.0f);
	Out.Offset     = ClampVec(Params.ColorGrading.Offset, -1.0f, 1.0f);
	Out.Film = Maho::FVec4{ (std::max)(Params.FilmSlope, 1.0e-3f),
		(std::max)(0.0f, (std::min)(Params.FilmToe, 1.0f)),
		(std::max)(0.0f, (std::min)(Params.FilmShoulder, 1.0f)),
		(std::max)(0.0f, (std::min)(Params.FilmBlackClip, 1.0f)) };
	Out.FilmExtra = Maho::FVec4{ (std::max)(0.0f, (std::min)(Params.FilmWhiteClip, 1.0f)),
		(std::max)(0.0f, (std::min)(Params.BlueCorrection, 1.0f)),
		(std::max)(0.0f, (std::min)(Params.ExpandGamut, 1.0f)),
		(std::max)(0.0f, (std::min)(Params.ToneCurveAmount, 1.0f)) };
	Out.Misc = Maho::FVec4{ 32.0f, 0.0f, 0.0f, 0.0f };
}

FPostProcessModule::FFrameParamBlocks FPostProcessModule::AcquireParamBlocks(
	const Maho::FPostProcessFrameDesc& Desc, bool bInitializeExposure, bool bTaaReset)
{
	FFrameParamBlocks Blocks;
	if (ParamBlocks.empty() || TaaParamBlocks.empty() || TsrParamBlocks.empty()
		|| BloomAdvancedParamBlocks.empty() || ExposureAdvancedParamBlocks.empty()
		|| ColorGradingParamBlocks.empty() || RHI == nullptr)
	{
		return Blocks;
	}
	auto Acquire = [this](auto& Pool, std::string_view Name)
	{
		return bTrackingFrame
			? Maho::AcquireFrameUpload(*RHI, Pool, KPostProcessParamSlots, AdmittedSlot, ParamCursor,
				{ KPostProcessParamBytes, Maho::ERHIBufferUsage::Uniform | Maho::ERHIBufferUsage::TransferDst,
					Maho::ERHIMemoryUsage::CpuToGpu, Name })
			: Pool[ParamCursor % KPostProcessParamSlots];
	};
	Blocks.Main = Acquire(ParamBlocks, "PostProcess.ParamBlock");
	Blocks.Taa  = Acquire(TaaParamBlocks, "PostProcess.TaaParamBlock");
	Blocks.Tsr  = Acquire(TsrParamBlocks, "PostProcess.TsrParamBlock");
	Blocks.BloomAdvanced = Acquire(BloomAdvancedParamBlocks, "PostProcess.BloomAdvancedParamBlock");
	Blocks.ExposureAdvanced = Acquire(ExposureAdvancedParamBlocks,
		"PostProcess.ExposureAdvancedParamBlock");
	Blocks.ColorGrading = Acquire(ColorGradingParamBlocks, "PostProcess.ColorGradingParamBlock");
	++ParamCursor;
	if (!Blocks.Main.IsValid() || !Blocks.Taa.IsValid() || !Blocks.Tsr.IsValid()
		|| !Blocks.BloomAdvanced.IsValid() || !Blocks.ExposureAdvanced.IsValid()
		|| !Blocks.ColorGrading.IsValid())
	{
		return FFrameParamBlocks{};
	}

	Maho::FPostProcessGpuParams ParamsBlock{};
	FillGpuParams(Desc, ParamsBlock);
	if (bInitializeExposure)
	{
		ParamsBlock.Timing.Y = 1.0f;
	}
	if (!RHI->UploadBuffer(Blocks.Main,
			std::as_bytes(std::span<const Maho::FPostProcessGpuParams>(&ParamsBlock, 1))))
	{
		MAHO_LOG_ERROR("PostProcess", "the parameter block upload failed");
		return FFrameParamBlocks{};
	}

	// The reset flag the SHADER sees must be the union the resolve actually acts on: the caller's flags
	// OR the module's own "this view's history has never been written" state (the very first frame after
	// `Initialize`, a resize, or the first frame of a new `HistoryViewId`). Without the second term the
	// first TAA frame would take the accumulate path over a history whose contents were discarded by the
	// `Undefined -> ShaderRead` transition -- the historical TAA reset leak (TSR already folded it in).
	const FHistoryViewSlot* HistorySlot = FindHistoryViewSlot(Desc.HistoryViewId);
	const bool bTaaHistoryValid = HistorySlot != nullptr && HistorySlot->bTaaHistoryValid;
	const bool bTsrHistoryValid = HistorySlot != nullptr && HistorySlot->bTsrHistoryValid;

	Maho::FTaaGpuParams TaaBlock{};
	FillTaaGpuParams(Desc, bTaaReset || !bTaaHistoryValid, TaaBlock);
	if (!RHI->UploadBuffer(Blocks.Taa,
			std::as_bytes(std::span<const Maho::FTaaGpuParams>(&TaaBlock, 1))))
	{
		MAHO_LOG_ERROR("PostProcess", "the TAA parameter block upload failed");
		return FFrameParamBlocks{};
	}

	Maho::FTsrGpuParams TsrBlock{};
	// The same union for TSR, keyed by this frame's `HistoryViewId`.
	FillTsrGpuParams(Desc, bTaaReset || !bTsrHistoryValid, TsrBlock);
	if (!RHI->UploadBuffer(Blocks.Tsr,
			std::as_bytes(std::span<const Maho::FTsrGpuParams>(&TsrBlock, 1))))
	{
		MAHO_LOG_ERROR("PostProcess", "the TSR parameter block upload failed");
		return FFrameParamBlocks{};
	}

	Maho::FBloomAdvancedGpuParams BloomAdvancedBlock{};
	FillBloomAdvancedParams(BloomAdvancedBlock);
	if (!RHI->UploadBuffer(Blocks.BloomAdvanced,
			std::as_bytes(std::span<const Maho::FBloomAdvancedGpuParams>(&BloomAdvancedBlock, 1))))
	{
		MAHO_LOG_ERROR("PostProcess", "the BloomAdvanced parameter block upload failed");
		return FFrameParamBlocks{};
	}

	// `ForceTarget` is the exact union the reference uses (`PostProcessEyeAdaptation.cpp:511-517`):
	// first frame / cut / manual / an inverted EV window / a negative adaptation speed. The module's
	// `bInitializeExposure` already ORs the host's `bResetExposure` and the never-written state.
	const bool bForceTarget = bInitializeExposure || !Params.bAutoExposure
		|| Params.MinEV100 >= Params.MaxEV100 || Params.AdaptSpeedUp < 0.0f || Params.AdaptSpeedDown < 0.0f;
	Maho::FExposureAdvancedGpuParams ExposureAdvancedBlock{};
	FillExposureAdvancedParams(bForceTarget, ExposureAdvancedBlock);
	if (!RHI->UploadBuffer(Blocks.ExposureAdvanced,
			std::as_bytes(std::span<const Maho::FExposureAdvancedGpuParams>(&ExposureAdvancedBlock, 1))))
	{
		MAHO_LOG_ERROR("PostProcess", "the ExposureAdvanced parameter block upload failed");
		return FFrameParamBlocks{};
	}

	Maho::FColorGradingGpuParams ColorGradingBlock{};
	FillColorGradingParams(ColorGradingBlock);
	if (!RHI->UploadBuffer(Blocks.ColorGrading,
			std::as_bytes(std::span<const Maho::FColorGradingGpuParams>(&ColorGradingBlock, 1))))
	{
		MAHO_LOG_ERROR("PostProcess", "the ColorGrading parameter block upload failed");
		return FFrameParamBlocks{};
	}
	return Blocks;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The passes
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FPostProcessModule::TransitionBuffer(Maho::IRHICommandList& List,
	Maho::FRHIBufferHandle Buffer, Maho::ERHIBufferState& Cursor, Maho::ERHIBufferState NewState)
{
	if (!Buffer.IsValid() || (Cursor == NewState && NewState != Maho::ERHIBufferState::StorageReadWrite
		&& NewState != Maho::ERHIBufferState::TransferDst))
	{
		return;
	}
	List.BufferBarrier(Buffer, Cursor, NewState);
	Cursor = NewState;
}

void FPostProcessModule::RecordBloom(Maho::IRHICommandList& List, Maho::FRHIBufferHandle Block,
	Maho::FRHIBufferHandle BloomAdvancedBlock, Maho::FRHITextureHandle Scene)
{
	const bool bPhysical = Params.bEnablePhysicalBloom && PrefilterPhysicalPipeline.IsValid()
		&& UpsamplePhysicalPipeline.IsValid();
	// ── Pass 1: prefilter (soft knee + Karis average), full resolution -> half resolution ───────
	{
		const Maho::ERHITextureState Old = bBloomDownRead[0] ? Maho::ERHITextureState::ShaderRead
															: Maho::ERHITextureState::Undefined;
		List.TransitionTexture(BloomDown[0], Old, Maho::ERHITextureState::StorageWrite);
		List.BindComputePipeline(bPhysical ? PrefilterPhysicalPipeline : PrefilterPipeline);
		List.BindUniformBuffer(Maho::KPostProcessUniformBinding, Block);
		if (bPhysical)
		{
			List.BindUniformBuffer(Maho::KBloomAdvancedUniformBinding, BloomAdvancedBlock);
			// The physical prefilter reads the PREVIOUS frame's exposure for its threshold. The adapt
			// pass left the row in ShaderRead; on the very first frame the creation seed is already
			// ShaderRead (see EnsureStaticResources).
			TransitionBuffer(List, ExposureBuffer, ExposureState, Maho::ERHIBufferState::ShaderRead);
			List.BindStorageBuffer(Maho::KPostProcessExposureReadSlot, ExposureBuffer);
		}
		List.BindSampledTexture(0, Scene, Maho::ERHISamplerType::LinearClamp);
		List.BindStorageTexture(0, BloomDown[0]);
		List.Dispatch((BloomWidth[0] + 7u) / 8u, (BloomHeight[0] + 7u) / 8u, 1u);
		List.TransitionTexture(BloomDown[0], Maho::ERHITextureState::StorageWrite,
			Maho::ERHITextureState::ShaderRead);
		bBloomDownRead[0] = true;
		++Stats.BloomPrefilters;
	}

	// ── Passes 2..5: the 13-tap dual-filter downsample, down to 1/32 ────────────────────────────
	for (std::uint32_t Mip = 1; Mip < Maho::KBloomMipCount; ++Mip)
	{
		const Maho::ERHITextureState Old = bBloomDownRead[Mip] ? Maho::ERHITextureState::ShaderRead
															  : Maho::ERHITextureState::Undefined;
		List.TransitionTexture(BloomDown[Mip], Old, Maho::ERHITextureState::StorageWrite);
		List.BindComputePipeline(DownsamplePipeline);
		List.BindUniformBuffer(Maho::KPostProcessUniformBinding, Block);
		List.BindSampledTexture(0, BloomDown[Mip - 1u], Maho::ERHISamplerType::LinearClamp);
		List.BindStorageTexture(0, BloomDown[Mip]);
		List.Dispatch((BloomWidth[Mip] + 7u) / 8u, (BloomHeight[Mip] + 7u) / 8u, 1u);
		List.TransitionTexture(BloomDown[Mip], Maho::ERHITextureState::StorageWrite,
			Maho::ERHITextureState::ShaderRead);
		bBloomDownRead[Mip] = true;
		++Stats.BloomDownsamples;
	}

	// ── Passes 6..9: the 9-tap tent progressive upsample, accumulating onto every finer level ───
	for (std::uint32_t Step = 0; Step < KUpsampleMipCount; ++Step)
	{
		const std::uint32_t         Mip    = KUpsampleMipCount - 1u - Step;
		const Maho::FRHITextureHandle Coarse = (Mip + 1u < KUpsampleMipCount) ? BloomUp[Mip + 1u]
																			: BloomDown[Mip + 1u];
		const float Weight = Params.BloomMipWeights[(std::min)(Mip, Maho::KBloomMipCount - 1u)];

		const Maho::ERHITextureState Old = bBloomUpRead[Mip] ? Maho::ERHITextureState::ShaderRead
															: Maho::ERHITextureState::Undefined;
		List.TransitionTexture(BloomUp[Mip], Old, Maho::ERHITextureState::StorageWrite);
		List.BindComputePipeline(bPhysical ? UpsamplePhysicalPipeline : UpsamplePipeline);
		List.BindUniformBuffer(Maho::KPostProcessUniformBinding, Block);
		if (bPhysical)
		{
			List.BindUniformBuffer(Maho::KBloomAdvancedUniformBinding, BloomAdvancedBlock);
		}
		List.BindSampledTexture(0, Coarse, Maho::ERHISamplerType::LinearClamp);
		List.BindSampledTexture(1, BloomDown[Mip], Maho::ERHISamplerType::LinearClamp);
		List.BindStorageTexture(0, BloomUp[Mip]);
		if (!bPhysical)
		{
			// The push is the ONE float `UpsamplePush.block` declares: the offset AND the size are the
			// generated numbers, so a second member in that block cannot be silently truncated here.
			List.PushComputeConstants(UpsamplePipeline,
				Maho::PostProcessDetail::KUpsamplePushOffset_LevelWeight,
				Maho::KUpsamplePushConstantBytes, &Weight);
		}
		List.Dispatch((BloomWidth[Mip] + 7u) / 8u, (BloomHeight[Mip] + 7u) / 8u, 1u);
		List.TransitionTexture(BloomUp[Mip], Maho::ERHITextureState::StorageWrite,
			Maho::ERHITextureState::ShaderRead);
		bBloomUpRead[Mip] = true;
		++Stats.BloomUpsamples;
	}
}

void FPostProcessModule::RecordExposure(Maho::IRHICommandList& List, Maho::FRHIBufferHandle Block,
	Maho::FRHIBufferHandle ExposureAdvancedBlock, Maho::FRHITextureHandle Scene)
{
	const bool bUe = Params.bUseUeEyeAdaptation && HistogramUePipeline.IsValid()
		&& AdaptUePipeline.IsValid();
	// ── The histogram: one shared-memory tile per 16x16 pixels ──────────────────────────────────
	if (Params.bAutoExposure)
	{
		TransitionBuffer(List, HistogramBuffer, HistogramState, Maho::ERHIBufferState::StorageReadWrite);
		List.BindComputePipeline(bUe ? HistogramUePipeline : HistogramPipeline);
		List.BindUniformBuffer(Maho::KPostProcessUniformBinding, Block);
		if (bUe)
		{
			List.BindUniformBuffer(Maho::KExposureAdvancedUniformBinding, ExposureAdvancedBlock);
		}
		List.BindSampledTexture(0, Scene, Maho::ERHISamplerType::NearestClamp);
		List.BindStorageBuffer(Maho::KPostProcessHistogramSlot, HistogramBuffer);
		List.Dispatch((Width + 15u) / 16u, (Height + 15u) / 16u, 1u);
		TransitionBuffer(List, HistogramBuffer, HistogramState, Maho::ERHIBufferState::ShaderRead);
		++Stats.HistogramPasses;
	}

	// ── The adaptation: percentile rejection -> target exposure -> log-space eye adaptation ─────
	TransitionBuffer(List, HistogramBuffer, HistogramState, Maho::ERHIBufferState::StorageReadWrite);
	TransitionBuffer(List, ExposureBuffer, ExposureState, Maho::ERHIBufferState::StorageReadWrite);
	List.BindComputePipeline(bUe ? AdaptUePipeline : AdaptPipeline);
	List.BindUniformBuffer(Maho::KPostProcessUniformBinding, Block);
	if (bUe)
	{
		List.BindUniformBuffer(Maho::KExposureAdvancedUniformBinding, ExposureAdvancedBlock);
	}
	List.BindStorageBuffer(Maho::KPostProcessHistogramSlot, HistogramBuffer);
	List.BindStorageBuffer(Maho::KPostProcessExposureSlot, ExposureBuffer);
	List.Dispatch(1, 1, 1);
	TransitionBuffer(List, HistogramBuffer, HistogramState, Maho::ERHIBufferState::ShaderRead);
	TransitionBuffer(List, ExposureBuffer, ExposureState, Maho::ERHIBufferState::ShaderRead);
	++Stats.ExposureAdapts;

	// The buffer now holds this frame's exposure, so the NEXT frame must adapt (not snap).
	bExposureNeedsInit = false;
}

Maho::FRHIPipelineHandle FPostProcessModule::EnsureFullscreenPipeline(
	std::span<FFullscreenPipeline> Cache, Maho::ERHIFormat ColorFormat,
	const Maho::FProgramId& FragmentProgram, std::uint32_t UniformBindingCount,
	std::uint32_t SampledCount, std::uint32_t StorageBufferCount, const char* DebugName)
{
	for (const FFullscreenPipeline& Variant : Cache)
	{
		if (Variant.Pipeline.IsValid() && Variant.ColorFormat == ColorFormat)
		{
			return Variant.Pipeline;
		}
	}
	FFullscreenPipeline* Slot = nullptr;
	for (FFullscreenPipeline& Variant : Cache)
	{
		if (!Variant.Pipeline.IsValid())
		{
			Slot = &Variant;
			break;
		}
	}
	if (Slot == nullptr || Render == nullptr)
	{
		return {};
	}
	Maho::IShaderProgramLibrary* ShaderLib = Maho::GetShaderProgramLibrary();
	if (ShaderLib == nullptr)
	{
		MAHO_LOG_ERROR("PostProcess",
			"the {} fullscreen stages cannot be acquired: no IShaderProgramLibrary is installed",
			DebugName);
		return {};
	}

	std::vector<std::uint32_t> VertexSpirv;
	std::vector<std::uint32_t> FragmentSpirv;
	std::string                VertexDiagnostic;
	std::string                FragmentDiagnostic;
	const bool bVertex = ShaderLib->AcquireProgramForDevice(KFullscreenVertexProgram,
		Maho::EShaderStageType::Vertex, {}, VertexSpirv, nullptr, &VertexDiagnostic);
	const bool bFragment = ShaderLib->AcquireProgramForDevice(FragmentProgram,
		Maho::EShaderStageType::Fragment, {}, FragmentSpirv, nullptr, &FragmentDiagnostic);
	if (!bVertex || !bFragment || VertexSpirv.empty() || FragmentSpirv.empty())
	{
		MAHO_LOG_ERROR("PostProcess",
			"the {} fullscreen stages could not be acquired from `ShaderLibrary.bin`: {} {}", DebugName,
			VertexDiagnostic, FragmentDiagnostic);
		return {};
	}

	Maho::FRHIGraphicsPipelineDesc Desc{};
	Desc.VertexSpirv                = VertexSpirv;
	Desc.FragmentSpirv              = FragmentSpirv;
	Desc.ColorFormat                = ColorFormat;
	Desc.DepthFormat                = Maho::ERHIFormat::Unknown;
	Desc.PushConstantBytes          = 0;
	// Both fullscreen stages (tone map / FXAA) read the `PostProcessBlock` at `binding 0` and nothing else.
	Desc.UniformBindingCount        = UniformBindingCount;
	Desc.SampledTextureBindingCount = SampledCount;
	Desc.StorageBufferBindingCount  = StorageBufferCount;
	Desc.bDepthTest                 = false;
	Desc.bDepthWrite                = false;
	Desc.CullMode                   = Maho::ERHICullMode::None;
	Desc.DebugName                  = DebugName;

	const Maho::FRHIPipelineHandle Pipeline = Render->GetOrCreateGraphicsPipeline(Desc);
	if (!Pipeline.IsValid())
	{
		MAHO_LOG_ERROR("PostProcess", "the {} pipeline creation failed", DebugName);
		return {};
	}
	Slot->ColorFormat = ColorFormat;
	Slot->Pipeline    = Pipeline;
	return Pipeline;
}

void FPostProcessModule::RecordToneMap(Maho::IRHICommandList& List, Maho::FRHIBufferHandle Block,
	Maho::FRHIBufferHandle BloomAdvancedBlock, Maho::FRHITextureHandle Scene,
	Maho::FRHITextureHandle Target, Maho::ERHIFormat TargetFormat, Maho::FRHITextureHandle Bloom)
{
	const Maho::FRHIPipelineHandle Pipeline = EnsureFullscreenPipeline(
		std::span<FFullscreenPipeline>(ToneMapVariants), TargetFormat, KToneMapFragmentProgram,
		Maho::KPostProcessAdvancedUniformBindingCount, 2u,
		Maho::KPostProcessToneMapStorageBufferCount, "PostProcess.ToneMap");
	if (!Pipeline.IsValid())
	{
		List.FailRecording();
		return;
	}

	const Maho::ERHITextureState Old = (Target == LdrIntermediate) ? IntermediateState
																  : Maho::ERHITextureState::ColorAttachment;
	// The intermediate is OURS (we track its layout); the caller's LDR target is not, and its contract
	// is "already in ColorAttachment", so it is never re-transitioned from a guessed state.
	if (Target == LdrIntermediate)
	{
		List.TransitionTexture(Target, Old, Maho::ERHITextureState::ColorAttachment);
	}

	Maho::FRHIRenderingColorAttachment Color{};
	Color.Texture    = Target;
	Color.LoadOp     = Maho::ERHILoadOp::Clear;
	Color.StoreOp    = Maho::ERHIStoreOp::Store;
	Color.ClearValue = Maho::FRHIClearColor{ 0.0f, 0.0f, 0.0f, 1.0f };

	Maho::FRHIRenderingInfo Info{};
	Info.RenderArea       = Maho::FRHIExtent2D{ Width, Height };
	Info.ColorAttachments = std::span<const Maho::FRHIRenderingColorAttachment>(&Color, 1);
	List.BeginRendering(Info);
	List.BindPipeline(Pipeline);
	List.BindUniformBuffer(Maho::KPostProcessUniformBinding, Block);
	List.BindUniformBuffer(Maho::KBloomAdvancedUniformBinding, BloomAdvancedBlock);
	List.BindSampledTexture(0, Scene, Maho::ERHISamplerType::LinearClamp);
	List.BindSampledTexture(1, Bloom, Maho::ERHISamplerType::LinearClamp);
	List.BindStorageBuffer(Maho::KPostProcessExposureReadSlot, ExposureBuffer);
	List.SetViewport(0.0f, 0.0f, static_cast<float>(Width), static_cast<float>(Height));
	List.SetScissor(0, 0, Width, Height);
	List.Draw(3);
	List.EndRendering();
	++Stats.ToneMapPasses;
}

void FPostProcessModule::RecordToneMapLut(Maho::IRHICommandList& List,
	Maho::FRHIBufferHandle Block, Maho::FRHIBufferHandle BloomAdvancedBlock,
	Maho::FRHITextureHandle Scene, Maho::FRHITextureHandle Target, Maho::ERHIFormat TargetFormat,
	Maho::FRHITextureHandle Bloom)
{
	const Maho::FRHIPipelineHandle Pipeline = EnsureFullscreenPipeline(
		std::span<FFullscreenPipeline>(ToneMapLutVariants), TargetFormat, KToneMapLutFragmentProgram,
		Maho::KPostProcessAdvancedUniformBindingCount, 3u,
		Maho::KPostProcessToneMapStorageBufferCount, "PostProcess.ToneMapLut");
	if (!Pipeline.IsValid())
	{
		List.FailRecording();
		return;
	}

	const Maho::ERHITextureState Old = (Target == LdrIntermediate) ? IntermediateState
																  : Maho::ERHITextureState::ColorAttachment;
	if (Target == LdrIntermediate)
	{
		List.TransitionTexture(Target, Old, Maho::ERHITextureState::ColorAttachment);
	}

	Maho::FRHIRenderingColorAttachment Color{};
	Color.Texture    = Target;
	Color.LoadOp     = Maho::ERHILoadOp::Clear;
	Color.StoreOp    = Maho::ERHIStoreOp::Store;
	Color.ClearValue = Maho::FRHIClearColor{ 0.0f, 0.0f, 0.0f, 1.0f };

	Maho::FRHIRenderingInfo Info{};
	Info.RenderArea       = Maho::FRHIExtent2D{ Width, Height };
	Info.ColorAttachments = std::span<const Maho::FRHIRenderingColorAttachment>(&Color, 1);
	List.BeginRendering(Info);
	List.BindPipeline(Pipeline);
	List.BindUniformBuffer(Maho::KPostProcessUniformBinding, Block);
	List.BindUniformBuffer(Maho::KBloomAdvancedUniformBinding, BloomAdvancedBlock);
	List.BindSampledTexture(0, Scene, Maho::ERHISamplerType::LinearClamp);
	List.BindSampledTexture(1, Bloom, Maho::ERHISamplerType::LinearClamp);
	// The 32^3 LUT: sampled slot 2 (binding 6). The sampler is LinearClamp; the value is already
	// device-encoded (sRGB), so the fragment must not encode it a second time.
	List.BindSampledTexture(2, ColorGradingLut, Maho::ERHISamplerType::LinearClamp);
	List.BindStorageBuffer(Maho::KPostProcessExposureReadSlot, ExposureBuffer);
	List.SetViewport(0.0f, 0.0f, static_cast<float>(Width), static_cast<float>(Height));
	List.SetScissor(0, 0, Width, Height);
	List.Draw(3);
	List.EndRendering();

	if (Target == LdrIntermediate)
	{
		List.TransitionTexture(Target, Maho::ERHITextureState::ColorAttachment,
			Maho::ERHITextureState::ShaderRead);
		IntermediateState = Maho::ERHITextureState::ShaderRead;
	}
	++Stats.ToneMapPasses;
}

void FPostProcessModule::RecordCombineLut(Maho::IRHICommandList& List,
	Maho::FRHIBufferHandle ColorGradingBlock)
{
	if (!CombineLutPipeline.IsValid() || !ColorGradingLut.IsValid())
	{
		List.FailRecording();
		return;
	}
	List.TransitionTexture(ColorGradingLut, ColorGradingLutState, Maho::ERHITextureState::StorageWrite);
	List.BindComputePipeline(CombineLutPipeline);
	List.BindUniformBuffer(Maho::KColorGradingUniformBinding, ColorGradingBlock);
	List.BindStorageTexture(0, ColorGradingLut);
	List.Dispatch(8u, 8u, 8u);
	List.TransitionTexture(ColorGradingLut, Maho::ERHITextureState::StorageWrite,
		Maho::ERHITextureState::ShaderRead);
	ColorGradingLutState = Maho::ERHITextureState::ShaderRead;
	bColorGradingLutValid = true;
	bColorGradingLutDirty = false;
	ColorGradingLutKey = MakeColorGradingKey(Params);
}

void FPostProcessModule::RecordFxaa(Maho::IRHICommandList& List, Maho::FRHIBufferHandle Block,
	Maho::FRHITextureHandle Source, Maho::FRHITextureHandle Target, Maho::ERHIFormat TargetFormat)
{
	const Maho::FRHIPipelineHandle Pipeline = EnsureFullscreenPipeline(
		std::span<FFullscreenPipeline>(FxaaVariants), TargetFormat, KFxaaFragmentProgram,
		Maho::KPostProcessUniformBindingCount, 1u, 0u, "PostProcess.FXAA");
	if (!Pipeline.IsValid())
	{
		List.FailRecording();
		return;
	}

	Maho::FRHIRenderingColorAttachment Color{};
	Color.Texture    = Target;
	Color.LoadOp     = Maho::ERHILoadOp::Clear;
	Color.StoreOp    = Maho::ERHIStoreOp::Store;
	Color.ClearValue = Maho::FRHIClearColor{ 0.0f, 0.0f, 0.0f, 1.0f };

	Maho::FRHIRenderingInfo Info{};
	Info.RenderArea       = Maho::FRHIExtent2D{ Width, Height };
	Info.ColorAttachments = std::span<const Maho::FRHIRenderingColorAttachment>(&Color, 1);
	List.BeginRendering(Info);
	List.BindPipeline(Pipeline);
	List.BindUniformBuffer(Maho::KPostProcessUniformBinding, Block);
	List.BindSampledTexture(0, Source, Maho::ERHISamplerType::LinearClamp);
	List.SetViewport(0.0f, 0.0f, static_cast<float>(Width), static_cast<float>(Height));
	List.SetScissor(0, 0, Width, Height);
	List.Draw(3);
	List.EndRendering();
	++Stats.FxaaPasses;
}

Maho::FRHITextureHandle FPostProcessModule::RecordTaa(Maho::IRHICommandList& List,
	Maho::FRHIBufferHandle TaaBlock, const Maho::FPostProcessFrameDesc& Desc,
	std::uint32_t HistorySlot)
{
	if (HistorySlot >= KHistoryViewSlots || !HistorySlots[HistorySlot].bUsed)
	{
		return {};
	}
	FHistoryViewSlot& Slot = HistorySlots[HistorySlot];

	// The reset decision is made ONCE, here, and it is the union of every reason THIS VIEW's history
	// cannot be trusted: the caller's own reset flag (the params block OR the frame's), and the slot's
	// "the history has never been written" flag (a fresh init / a resize / the first frame of a new
	// `HistoryViewId`, all of which create or clear the pair).
	const bool bReset = Params.Taa.bResetHistory || Desc.bResetTaaHistory || !Slot.bTaaHistoryValid;

	const std::uint32_t ReadIndex  = Slot.TaaHistoryIndex;
	const std::uint32_t WriteIndex = (Slot.TaaHistoryIndex + 1u) & 1u;
	const Maho::FRHITextureHandle ReadTexture  = Slot.TaaHistory[ReadIndex];
	const Maho::FRHITextureHandle WriteTexture = Slot.TaaHistory[WriteIndex];
	if (!ReadTexture.IsValid() || !WriteTexture.IsValid() || !TaaBlock.IsValid())
	{
		return {};
	}

	// The depth buffer is the caller's, and its contract is the one every read target has: it must be
	// `ShaderRead` on entry. It is NOT re-transitioned here (the caller owns it), exactly like the LDR
	// target, so the plugin never guesses a layout it does not own.
	//
	// The velocity buffer is optional; when it is absent the pass must still bind SOMETHING at
	// `binding = 6` (a descriptor a shader declares is always validated), so the 1x1 black fallback
	// stands in and `uTaaMisc.z == 0` tells the kernel to ignore it.
	const Maho::FRHITextureHandle Velocity = Desc.VelocityTexture.IsValid() ? Desc.VelocityTexture
																		  : BlackFallback;

	// The history the pass READS must be in `ShaderRead` even on the reset frame: the descriptor is bound
	// and the kernel's branch is transparent to the validator, so an `Undefined` layout would be an error
	// even though the texel is never sampled. Coming from `Undefined` discards the contents, which is
	// exactly right for a reset.
	List.TransitionTexture(ReadTexture, Slot.TaaHistoryState[ReadIndex],
		Maho::ERHITextureState::ShaderRead);
	Slot.TaaHistoryState[ReadIndex] = Maho::ERHITextureState::ShaderRead;
	List.TransitionTexture(WriteTexture, Slot.TaaHistoryState[WriteIndex],
		Maho::ERHITextureState::StorageWrite);

	List.BindComputePipeline(TaaPipeline);
	// `binding = 0` of THIS pipeline is the TAA block, NOT the post-process block.
	List.BindUniformBuffer(Maho::KTaaUniformBinding, TaaBlock);
	List.BindSampledTexture(0, Desc.SceneColor, Maho::ERHISamplerType::LinearClamp);
	List.BindSampledTexture(1, Desc.DepthTexture, Maho::ERHISamplerType::NearestClamp);
	List.BindSampledTexture(2, Velocity, Maho::ERHISamplerType::NearestClamp);
	List.BindSampledTexture(3, ReadTexture, Maho::ERHISamplerType::LinearClamp);
	// Set 0 storage slot 0 == `binding = 20` (`KStorageImageBindingBase + 0`), NEVER `16..19`: that range
	// belongs to the storage-BUFFER group and binding a storage image there is a validation error.
	List.BindStorageTexture(0, WriteTexture);
	List.Dispatch((Width + 7u) / 8u, (Height + 7u) / 8u, 1u);
	List.TransitionTexture(WriteTexture, Maho::ERHITextureState::StorageWrite,
		Maho::ERHITextureState::ShaderRead);
	Slot.TaaHistoryState[WriteIndex] = Maho::ERHITextureState::ShaderRead;

	// The image the chain consumes this frame is the one just written; the pair swaps.
	Slot.TaaHistoryIndex  = WriteIndex;
	Slot.bTaaHistoryValid = true;
	ActiveHistorySlot     = HistorySlot;
	++Stats.TaaPasses;
	if (bReset)
	{
		++Stats.TaaHistoryResets;
	}
	return WriteTexture;
}

Maho::FRHITextureHandle FPostProcessModule::RecordTsr(Maho::IRHICommandList& List,
	Maho::FRHIBufferHandle TsrBlock, const Maho::FPostProcessFrameDesc& Desc,
	std::uint32_t HistorySlot)
{
	if (HistorySlot >= KHistoryViewSlots || !HistorySlots[HistorySlot].bUsed)
	{
		return {};
	}
	FHistoryViewSlot& Slot = HistorySlots[HistorySlot];

	// The reset decision mirrors `RecordTaa`'s exactly, but against THIS VIEW's TSR slot: the caller's own
	// flags (the params block OR the frame's) folded together with the slot's "the history has never been
	// written" state (a fresh init / a resize / the first frame of a new `HistoryViewId`).
	const bool bReset = Params.Taa.bResetHistory || Desc.bResetTaaHistory || !Slot.bTsrHistoryValid;

	const std::uint32_t           ReadIndex    = Slot.TsrHistoryIndex;
	const std::uint32_t           WriteIndex   = (Slot.TsrHistoryIndex + 1u) & 1u;
	const Maho::FRHITextureHandle ReadTexture  = Slot.TsrHistory[ReadIndex];
	const Maho::FRHITextureHandle WriteTexture = Slot.TsrHistory[WriteIndex];
	if (!ReadTexture.IsValid() || !WriteTexture.IsValid() || !TsrBlock.IsValid()
		|| !TsrPipeline.IsValid())
	{
		return {};
	}

	// THE INTERNAL IMAGE: the low-resolution scene the renderer shaded. A frame that names none is a 100%
	// render-scale frame, and then `SceneColor` IS the internal image -- the 3x3 bilinear Catmull-Rom is the
	// exact identity there (a target pixel lands on a texel centre, so the outer weights are zero), which is
	// what makes the fallback free instead of a second code path.
	const bool                    bHasInternal = Desc.TsrInternalColor.IsValid();
	const Maho::FRHITextureHandle Internal = bHasInternal ? Desc.TsrInternalColor : Desc.SceneColor;

	// The velocity buffer is optional; when it is absent the pass must still bind SOMETHING at
	// `binding = 6` (a descriptor a shader declares is always validated), so the 1x1 black fallback stands
	// in and `uTsrMisc.y == 0` tells the kernel to use the static reprojection instead.
	const Maho::FRHITextureHandle Velocity = Desc.VelocityTexture.IsValid() ? Desc.VelocityTexture
																		  : BlackFallback;

	// The history the pass READS must be `ShaderRead` even on the reset frame: the descriptor is bound and
	// the kernel's branch is transparent to the validator, so an `Undefined` layout would be an error even
	// though the texel is never sampled. Coming from `Undefined` discards the contents, which is exactly
	// right for a reset.
	List.TransitionTexture(ReadTexture, Slot.TsrHistoryState[ReadIndex],
		Maho::ERHITextureState::ShaderRead);
	Slot.TsrHistoryState[ReadIndex] = Maho::ERHITextureState::ShaderRead;
	List.TransitionTexture(WriteTexture, Slot.TsrHistoryState[WriteIndex],
		Maho::ERHITextureState::StorageWrite);

	List.BindComputePipeline(TsrPipeline);
	// `binding = 0` of THIS pipeline is the TSR block (224 bytes), NOT the post-process block.
	List.BindUniformBuffer(Maho::KTsrUniformBinding, TsrBlock);
	List.BindSampledTexture(0, Internal, Maho::ERHISamplerType::LinearClamp);
	List.BindSampledTexture(1, Desc.DepthTexture, Maho::ERHISamplerType::NearestClamp);
	List.BindSampledTexture(2, Velocity, Maho::ERHISamplerType::NearestClamp);
	List.BindSampledTexture(3, ReadTexture, Maho::ERHISamplerType::LinearClamp);
	// Set 0 storage slot 0 == `binding = 20` (`KStorageImageBindingBase + 0`), NEVER `16..19`: that range
	// belongs to the storage-BUFFER group and binding a storage image there is a validation error.
	List.BindStorageTexture(0, WriteTexture);
	List.Dispatch((Width + 7u) / 8u, (Height + 7u) / 8u, 1u);
	List.TransitionTexture(WriteTexture, Maho::ERHITextureState::StorageWrite,
		Maho::ERHITextureState::ShaderRead);
	Slot.TsrHistoryState[WriteIndex] = Maho::ERHITextureState::ShaderRead;

	// The image the chain consumes this frame is the one just written; the pair swaps.
	Slot.TsrHistoryIndex  = WriteIndex;
	Slot.bTsrHistoryValid = true;
	ActiveHistorySlot     = HistorySlot;
	++Stats.TsrPasses;
	// WAVE 2C: a reconstruction happened when an internal image was supplied OR the frame declared a
	// low-resolution internal extent different from the output (a host that passes its low-res SceneColor
	// as the internal image without filling `TsrInternalColor`). At 100% with no internal image this
	// stays 0, preserving `MotionVectorTsrTests`' exact assertion.
	if (bHasInternal || (Desc.TsrInternalWidth > 0u && Desc.TsrInternalWidth != Width))
	{
		++Stats.TsrReconstructionPasses;
	}
	if (bReset)
	{
		++Stats.TsrHistoryResets;
	}
	return WriteTexture;
}

bool FPostProcessModule::RecordChain(Maho::IRHICommandList& List, const FFrameParamBlocks& Blocks,
	const Maho::FPostProcessFrameDesc& Desc)
{
	// 0) The temporal stage: TSR when the caller asked for it, otherwise TAA, otherwise nothing. The two are
	//    mutually exclusive by construction (the AA mode names exactly one of them), so this is a strict
	//    priority chain and never a double resolve into the same history.
	//
	// `Scene` is therefore whatever the resolve produced, or the caller's own HDR image when neither ran
	// (the pre-W1B.3 behaviour, byte for byte: no extra allocation, no extra dispatch).
	Maho::FRHITextureHandle Scene = Desc.SceneColor;
	const std::uint32_t HistorySlot = FindHistoryViewSlotIndex(Desc.HistoryViewId);
	if (ShouldRunTsr(Desc))
	{
		if (const Maho::FRHITextureHandle Resolved = RecordTsr(List, Blocks.Tsr, Desc, HistorySlot);
			Resolved.IsValid())
		{
			Scene = Resolved;
		}
	}
	else if (ShouldRunTaa(Desc))
	{
		if (const Maho::FRHITextureHandle Resolved = RecordTaa(List, Blocks.Taa, Desc, HistorySlot);
			Resolved.IsValid())
		{
			Scene = Resolved;
		}
	}

	// The AA mode decides the tail of the chain. `Fxaa` is the historical behaviour: `bEnableFxaa` AND
	// the mode, so a caller that only flips `AntiAliasingType` to `Taa` / `Tsr` also turns FXAA off (running
	// both would blur the temporally resolved image twice).
	const bool bTemporalRan = (Scene != Desc.SceneColor);
	const bool bFxaa   = Params.bEnableFxaa && Params.AntiAliasingType == Maho::EAntiAliasingType::Fxaa
		&& !bTemporalRan;
	const bool bBloom = Params.bEnableBloom;

	// 1) Bloom: prefilter -> 4 downsamples -> 4 tent upsamples (9 dispatches).
	if (bBloom)
	{
		RecordBloom(List, Blocks.Main, Blocks.BloomAdvanced, Scene);
	}

	// 2) Auto exposure: histogram -> adaptation (the exposure ends up `ShaderRead` for the draw).
	RecordExposure(List, Blocks.Main, Blocks.ExposureAdvanced, Scene);

	// WAVE 2C: the ACES 3D LUT is baked lazily, ONCE per parameter change / resize / initialise. The
	// dirty flag and the exact key both have to agree: a rejected frame rolls the key back with the
	// texture's claimed contents, so the next frame rebakes instead of trusting a lost dispatch.
	const bool bUseLut = Params.bUseAcesColorGradingLut && ColorGradingLut.IsValid()
		&& CombineLutPipeline.IsValid();
	if (bUseLut)
	{
		const bool bKeyStale = !bColorGradingLutValid
			|| !ColorGradingKeyEquals(ColorGradingLutKey, MakeColorGradingKey(Params));
		if (bColorGradingLutDirty || bKeyStale)
		{
			RecordCombineLut(List, Blocks.ColorGrading);
		}
	}

	// 3) Tone map: the composite + grade + sRGB into the intermediate (or straight into the target).
	const Maho::FRHITextureHandle Bloom = bBloom ? BloomUp[0] : BlackFallback;
	if (bFxaa)
	{
		if (bUseLut)
		{
			RecordToneMapLut(List, Blocks.Main, Blocks.BloomAdvanced, Scene, LdrIntermediate,
				Maho::ERHIFormat::R8G8B8A8_UNorm, Bloom);
		}
		else
		{
			RecordToneMap(List, Blocks.Main, Blocks.BloomAdvanced, Scene, LdrIntermediate,
				Maho::ERHIFormat::R8G8B8A8_UNorm, Bloom);
		}
		// 4) FXAA over the graded LDR image.
		RecordFxaa(List, Blocks.Main, LdrIntermediate, Desc.LdrColor, Desc.LdrFormat);
	}
	else if (bUseLut)
	{
		RecordToneMapLut(List, Blocks.Main, Blocks.BloomAdvanced, Scene, Desc.LdrColor, Desc.LdrFormat,
			Bloom);
	}
	else
	{
		RecordToneMap(List, Blocks.Main, Blocks.BloomAdvanced, Scene, Desc.LdrColor, Desc.LdrFormat,
			Bloom);
	}
	++Stats.Frames;
	return true;
}

bool FPostProcessModule::RecordPostProcess(Maho::IRHI& Rhi, Maho::IRHICommandList& List,
	const Maho::FPostProcessFrameDesc& Desc)
{
	if (!bInitialized || !Desc.SceneColor.IsValid() || !Desc.LdrColor.IsValid())
	{
		return false;
	}
	if (Desc.Width == 0u || Desc.Height == 0u)
	{
		return false;
	}
	if (!EnsureGpuResources(Desc.Width, Desc.Height))
	{
		return false;
	}
	if (!PrefilterPipeline.IsValid() || !HistogramPipeline.IsValid() || !AdaptPipeline.IsValid()
		|| !ExposureBuffer.IsValid())
	{
		return false;
	}
	// `SetParams` may have moved `Tsr.RenderScale` since the last resize, so the internal extent the host
	// is told about is re-derived here, once per frame, before any TSR block is filled from it.
	RefreshTsrInternalExtent();
	// Each view's temporal history is allocated on the FIRST frame that actually asks for that mode:
	// a project that never enables TSR pays nothing for it, and a second `HistoryViewId` pays nothing
	// until its own first frame (which takes the reset path). A failed allocation is not fatal --
	// `RecordTaa` / `RecordTsr` then answer "no resolve" and the chain keeps the caller's scene colour.
	const bool bWantTaa = ShouldRunTaa(Desc);
	const bool bWantTsr = ShouldRunTsr(Desc);
	if (bWantTaa || bWantTsr)
	{
		(void)EnsureHistoryViewSlot(Desc.HistoryViewId, bWantTaa, bWantTsr);
	}
	// `bResetExposure` is the caller asking for a snap (a scene cut / a camera teleport), so it is ORed	// with the module's own "the buffer has never been written" flag. The TAA / TSR reset flags fold in
	// the per-view "this slot's history has never been written" state inside `AcquireParamBlocks`.
	const FFrameParamBlocks Blocks = AcquireParamBlocks(Desc,
		bExposureNeedsInit || Desc.bResetExposure, Params.Taa.bResetHistory || Desc.bResetTaaHistory);
	if (!Blocks.Main.IsValid() || !Blocks.Taa.IsValid() || !Blocks.Tsr.IsValid()
		|| !Blocks.BloomAdvanced.IsValid() || !Blocks.ExposureAdvanced.IsValid()
		|| !Blocks.ColorGrading.IsValid())
	{
		return false;
	}
	CurrentFrame = Desc;
	bFrameValid  = true;
	(void)Rhi;
	return RecordChain(List, Blocks, Desc);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The frame-graph path (the feature's contribution)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FPostProcessModule::TrackFrame(Maho::IRDGBuilder& Graph, std::size_t Slot)
{
	if (bTrackingFrame) return;
	Graph.OnFrameSubmitted([this, Saved = static_cast<FPostProcessSubmission&>(*this)]
		(const Maho::FRHIFrameReceipt& Receipt) mutable
	{
		bTrackingFrame = false;
		if (!Receipt.Epoch)
		{
			// A resized pyramid cannot regain its old images. Independent
			// histogram and exposure buffers still have their previous states.
			if (HistoryEpoch != Saved.HistoryEpoch)
			{
				Saved.bFrameValid = false;
				Saved.CurrentFrame = {};
				for (auto& Read : Saved.bBloomDownRead) Read = false;
				for (auto& Read : Saved.bBloomUpRead) Read = false;
				Saved.IntermediateState = Maho::ERHITextureState::Undefined;
				Saved.Stats.TsrInternalWidth = TsrInternalWidth;
				Saved.Stats.TsrInternalHeight = TsrInternalHeight;
				// The LUT texture survived the resize, but any bake the failed frame recorded must be
				// redone: force the next LUT-path frame through the dirty branch.
				Saved.bColorGradingLutDirty = true;
				Saved.bColorGradingLutValid = false;
				Saved.ColorGradingLutState = Maho::ERHITextureState::Undefined;
			}
			// Roll the per-`HistoryViewId` slot table back too: textures the failed frame created are
			// destroyed, a snapshotted slot whose handles were evicted / resized is dropped instead of
			// being resurrected as a stale handle.
			RejectHistoryFrame(Saved);
			static_cast<FPostProcessSubmission&>(*this) = Saved;
		}
	});
	AdmittedSlot = Slot;
	ParamCursor = 0;
	bTrackingFrame = true;
}

void FPostProcessModule::SetupFramePasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv)
{
	// A chain owned by another feature may already be recording. Inspect
	// its frame state only when the standalone graph path is configured.
	if (!bInitialized || !Config.SceneColorTargetName || !Config.LdrColorTargetName || !bFrameValid)
	{
		return;
	}
	TrackFrame(RDG, Adv.Slot);
	++Stats.FeatureFrames;
	const Maho::FRDGTextureHandle SceneGraph = RDG.ImportRenderTarget(Config.SceneColorTargetName);
	const Maho::FRDGTextureHandle LdrGraph   = RDG.ImportRenderTarget(Config.LdrColorTargetName);
	if (!SceneGraph.IsValid() || !LdrGraph.IsValid())
	{
		return;
	}

	const Maho::FRHIExtent2D Extent = RDG.GetTextureExtent(LdrGraph);
	Maho::FPostProcessFrameDesc Desc = CurrentFrame;
	Desc.Width     = Extent.Width;
	Desc.Height    = Extent.Height;
	Desc.LdrFormat = RDG.GetTextureFormat(LdrGraph);
	// The two RHI handles below are only placeholders: the pass lambda resolves the REAL textures from
	// the graph context (the RDG has not resolved them yet at setup time).
	Desc.SceneColor = {};
	Desc.LdrColor   = {};
	if (!EnsureGpuResources(Desc.Width, Desc.Height))
	{
		RDG.FailFrame();
		return;
	}
	// The graph path must publish the same internal extent the explicit path does (`SetParams` may have moved
	// `Tsr.RenderScale` since the last resize), and allocate the TSR pair the pass is about to need.
	RefreshTsrInternalExtent();
	const bool bWantTaa = ShouldRunTaa(Desc);
	const bool bWantTsr = ShouldRunTsr(Desc);
	if (bWantTaa || bWantTsr)
	{
		(void)EnsureHistoryViewSlot(Desc.HistoryViewId, bWantTaa, bWantTsr);
	}
	// The same two blocks the explicit path uploads. The TAA inputs (`DepthTexture`, the matrices, the
	// jitter) come from whatever the host published through `SetFrameDesc`, because the frame graph knows
	// the colour targets by NAME but has no notion of a depth / velocity buffer.
	const FFrameParamBlocks Blocks = AcquireParamBlocks(Desc,
		bExposureNeedsInit || Desc.bResetExposure, Params.Taa.bResetHistory || Desc.bResetTaaHistory);
	if (!Blocks.Main.IsValid() || !Blocks.Taa.IsValid() || !Blocks.Tsr.IsValid()
		|| !Blocks.BloomAdvanced.IsValid() || !Blocks.ExposureAdvanced.IsValid()
		|| !Blocks.ColorGrading.IsValid())
	{
		RDG.FailFrame();
		return;
	}

	// ONE pass: the chain is a single unit from the graph's point of view (it owns every internal
	// transition of its own pyramid, exactly like the explicit path does).
	(void)RDG.AddPass("PostProcess.Chain",
		[SceneGraph, LdrGraph, Blocks, Desc, this](Maho::IRDGPassBuilder& Pass) -> Maho::FRDGExecuteFn
		{
			Pass.ReadTexture(SceneGraph, Maho::ERHITextureState::ShaderRead);
			Pass.WriteTexture(LdrGraph, Maho::ERHITextureState::ColorAttachment);
			return [SceneGraph, LdrGraph, Blocks, Desc, this](const Maho::FRDGPassContext& Context)
			{
				const Maho::FRHITextureHandle Scene = Context.GetRHITexture(SceneGraph);
				const Maho::FRHITextureHandle Ldr   = Context.GetRHITexture(LdrGraph);
				if (!Scene.IsValid() || !Ldr.IsValid())
				{
					return;
				}
				Maho::FPostProcessFrameDesc Frame = Desc;
				Frame.SceneColor = Scene;
				Frame.LdrColor   = Ldr;
				CurrentFrame     = Frame;
				if (!RecordChain(Context.CommandList, Blocks, Frame))
					Context.CommandList.FailRecording();
			};
		});
}

} // namespace

// No runtime dependency: the CPU reference is pure value math and every GPU object is created only when
// the host calls `Initialize`, so nothing here needs `RHI` / `Render` to be installed.
static constexpr const char* KPostProcessDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FPostProcessModule, "PostProcess", KPostProcessDependencies)
