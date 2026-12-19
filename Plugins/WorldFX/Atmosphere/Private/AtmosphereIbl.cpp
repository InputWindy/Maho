/// @file
/// @brief Wave 2A real-time sky IBL implementation: capture -> mip chain -> GGX prefilter -> SH and the
///        one-time CPU split-sum BRDF LUT. See `AtmosphereIbl.h` for the ownership / layout contract.
#include "AtmosphereIbl.h"

#include <Log/ILog.h>
#include <Render/IRender.h>
#include <Shader/IShaderProgramLibrary.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <vector>

namespace
{

/// @brief The offline program ids this chain acquires. They are the exact `"Atmosphere.Ibl.*"` entries
///        of `cmake/MahoOfflineShaderPack.py`'s `build_program_list` (the contract between the packer
///        and the run-time acquisition; a drift is refused by `AcquireProgramForDevice`).
constexpr Maho::FProgramId KSkyCaptureProgram = Maho::FProgramId::FromLiteral("Atmosphere.Ibl.SkyCapture");
constexpr Maho::FProgramId KDownsampleProgram =
	Maho::FProgramId::FromLiteral("Atmosphere.Ibl.DownsampleCube");
constexpr Maho::FProgramId KPrefilterProgram =
	Maho::FProgramId::FromLiteral("Atmosphere.Ibl.PrefilterSpecular");
constexpr Maho::FProgramId KDiffuseShProgram = Maho::FProgramId::FromLiteral("Atmosphere.Ibl.DiffuseSh");

/// @brief UE 5.6 `SystemTextures.cpp:603-615`: the split-sum LUT is 128x32; here bounded to a sane
///        extent for callers that override it.
constexpr std::uint32_t KIblMinBrdfExtent = 8u;
constexpr std::uint32_t KIblMaxBrdfExtent = 512u;

/// @brief Bit-reverse for the Hammersley sequence (`E2 = ReverseBits(i) / 2^32`, UE
///        `SystemTextures.cpp:655`).
[[nodiscard]] std::uint32_t ReverseBits32(std::uint32_t Value) noexcept
{
	Value = ((Value & 0x55555555u) << 1u) | ((Value >> 1u) & 0x55555555u);
	Value = ((Value & 0x33333333u) << 2u) | ((Value >> 2u) & 0x33333333u);
	Value = ((Value & 0x0F0F0F0Fu) << 4u) | ((Value >> 4u) & 0x0F0F0F0Fu);
	Value = ((Value & 0x00FF00FFu) << 8u) | ((Value >> 8u) & 0x00FF00FFu);
	Value = (Value << 16u) | (Value >> 16u);
	return Value;
}

/// @brief IEEE-754 binary32 -> binary16, round-to-nearest-even (the format of `R16G16_SFloat`).
///
/// Values are clamped to `[0, 1]` by the caller, but the converter is complete (normal, subnormal,
/// zero, Inf and NaN) so the table would stay exact if a future extent/term widened the range.
[[nodiscard]] std::uint16_t FloatToHalf(float Value) noexcept
{
	std::uint32_t Bits = 0u;
	std::memcpy(&Bits, &Value, sizeof(Bits));
	const std::uint32_t Sign = (Bits >> 16u) & 0x8000u;
	Bits &= 0x7FFFFFFFu;

	if (Bits > 0x7F800000u)
	{
		return static_cast<std::uint16_t>(Sign | 0x7E00u); // quiet NaN
	}
	if (Bits >= 0x47800000u)
	{
		return static_cast<std::uint16_t>(Sign | 0x7C00u); // Inf / overflow
	}
	if (Bits < 0x38800000u)
	{
		// Half subnormal / zero: 0x38800000 is 2^-14, the smallest normal half. 0x33000000 is
		// 2^-25, below half the smallest subnormal, so it must round to zero.
		if (Bits < 0x33000000u)
		{
			return static_cast<std::uint16_t>(Sign);
		}
		const std::uint32_t Exponent = Bits >> 23u;
		const std::uint32_t Shift = 126u - Exponent; // 14 .. 23
		const std::uint32_t Significand = 0x800000u | (Bits & 0x7FFFFFu);
		const std::uint32_t Result = Significand >> Shift;
		const std::uint32_t Remainder = Significand & ((1u << Shift) - 1u);
		const std::uint32_t Half = 1u << (Shift - 1u);
		std::uint32_t HalfBits = Result;
		if (Remainder > Half || (Remainder == Half && (HalfBits & 1u) != 0u))
		{
			++HalfBits;
		}
		return static_cast<std::uint16_t>(Sign | HalfBits);
	}
	const std::uint32_t Exponent = (Bits >> 23u) - 112u;
	const std::uint32_t Mantissa = Bits & 0x7FFFFFu;
	std::uint32_t HalfBits = Sign | (Exponent << 10u) | (Mantissa >> 13u);
	const std::uint32_t Remainder = Mantissa & 0x1FFFu;
	if (Remainder > 0x1000u || (Remainder == 0x1000u && (HalfBits & 1u) != 0u))
	{
		++HalfBits;
	}
	return static_cast<std::uint16_t>(HalfBits);
}

/// @brief The UE 5.6 `SystemTextures.cpp:634-735` preintegrated GF, exactly: 128 Hammersley samples
///        per texel, x = NoV, y = Roughness, GGX Smith visibility + Schlick Fresnel.
///
/// The `C` term UE also accumulates is the diffuse FD90 term, which `SystemTextures.cpp:712-733` does
/// NOT store (only A and B are written), so it is deliberately not computed here.
/// @param OutHalfs `Width * Height * 2` half values, row-major, `(A, B)` per texel.
void BuildPreintegratedGf(std::uint32_t Width, std::uint32_t Height, std::uint16_t* OutHalfs) noexcept
{
	constexpr float KPi = 3.14159265358979323846f;
	const std::uint32_t NumSamples = 128u;
	for (std::uint32_t Y = 0u; Y < Height; ++Y)
	{
		const float Roughness = (static_cast<float>(Y) + 0.5f) / static_cast<float>(Height);
		const float M = Roughness * Roughness;
		const float M2 = M * M;
		for (std::uint32_t X = 0u; X < Width; ++X)
		{
			const float NoV = (static_cast<float>(X) + 0.5f) / static_cast<float>(Width);
			const float SinV = std::sqrt((std::max)(1.0f - NoV * NoV, 0.0f));
			float A = 0.0f;
			float B = 0.0f;
			for (std::uint32_t Index = 0u; Index < NumSamples; ++Index)
			{
				const float E1 = static_cast<float>(Index) / static_cast<float>(NumSamples);
				// UE: `float E2 = (double)ReverseBits(i) / (double)0x100000000LL;`
				const float E2 = static_cast<float>(
					static_cast<double>(ReverseBits32(Index)) / 4294967296.0);
				const float Phi = 2.0f * KPi * E1;
				const float CosPhi = std::cos(Phi);
				const float CosTheta = std::sqrt((std::max)((1.0f - E2)
					/ (std::max)(1.0f + (M2 - 1.0f) * E2, 1.0e-12f), 0.0f));
				const float SinTheta = std::sqrt((std::max)(1.0f - CosTheta * CosTheta, 0.0f));

				// V = (sin, 0, cos) with the surface normal along +Z; H from the GGX distribution.
				// `NoL` consumes only `Lz`, and `VoH` only `Hx` / `Hz`; the remaining reflection-vector
				// components have no consumer in this isotropic, normal-aligned integrand.
				const float Hx = SinTheta * CosPhi;
				const float Hz = CosTheta;
				const float VoH = SinV * Hx + NoV * Hz;
				const float Lz = 2.0f * VoH * Hz - NoV;
				const float NoL = (std::max)(Lz, 0.0f);
				const float NoH = (std::max)(Hz, 0.0f);
				const float VoHPositive = (std::max)(VoH, 0.0f);
				if (NoL > 0.0f && NoH > 0.0f)
				{
					// UE `SystemTextures.cpp:669-676`.
					const float VisSmithV = NoL * (NoV * (1.0f - M) + M);
					const float VisSmithL = NoV * (NoL * (1.0f - M) + M);
					const float Vis = 0.5f / (std::max)(VisSmithV + VisSmithL, 1.0e-12f);
					const float NoLVisPdf = NoL * Vis * (4.0f * VoHPositive / NoH);
					float Fc = 1.0f - VoHPositive;
					const float Fc2 = Fc * Fc;
					Fc *= Fc2 * Fc2; // Fc = (1 - VoH)^5
					A += NoLVisPdf * (1.0f - Fc);
					B += NoLVisPdf * Fc;
				}
			}
			const float InvSamples = 1.0f / static_cast<float>(NumSamples);
			A = (std::max)(0.0f, (std::min)(A * InvSamples, 1.0f));
			B = (std::max)(0.0f, (std::min)(B * InvSamples, 1.0f));
			const std::size_t Dest = (static_cast<std::size_t>(Y) * Width + X) * 2u;
			OutHalfs[Dest] = FloatToHalf(A);
			OutHalfs[Dest + 1u] = FloatToHalf(B);
		}
	}
}

} // namespace

namespace Maho::AtmosphereDetail
{

void FAtmosphereIbl::FillGpuBuffer(FAtmosphereIblGpuBuffer& OutBuffer) const noexcept
{
	for (std::uint32_t Index = 0u; Index < 8u; ++Index)
	{
		OutBuffer.OutIrradianceEnvMapSH[Index] = FVec4{ 0.0f, 0.0f, 0.0f, 0.0f };
	}
	OutBuffer.CaptureParams = FVec4{ Config.Intensity,
		Config.bLowerHemisphereSolid ? 1.0f : 0.0f, static_cast<float>(MipCount),
		static_cast<float>(CubeSize) };
	OutBuffer.LowerHemisphereColor = FVec4{ Config.LowerHemisphereColor.X, Config.LowerHemisphereColor.Y,
		Config.LowerHemisphereColor.Z, 0.0f };
}

bool FAtmosphereIbl::EnsurePipelines()
{
	using namespace Maho;
	if (Render == nullptr)
	{
		MAHO_LOG_ERROR("Atmosphere.Ibl", "no IRenderService is installed; the IBL pipelines cannot be created");
		return false;
	}
	IShaderProgramLibrary* ShaderLib = GetShaderProgramLibrary();
	if (ShaderLib == nullptr)
	{
		MAHO_LOG_ERROR("Atmosphere.Ibl", "no IShaderProgramLibrary is installed; the IBL kernels cannot be acquired");
		return false;
	}
	const auto Compile = [this, ShaderLib](const FProgramId& ProgramId, const char* DebugName,
								std::uint32_t Sampled, std::uint32_t StorageImages,
								std::uint32_t StorageBuffers) -> FRHIComputePipelineHandle
	{
		std::vector<std::uint32_t> Spirv;
		std::string                Diagnostic;
		if (!ShaderLib->AcquireProgramForDevice(ProgramId, EShaderStageType::Compute, {}, Spirv, nullptr,
				&Diagnostic)
			|| Spirv.empty())
		{
			MAHO_LOG_ERROR("Atmosphere.Ibl", "the {} kernel could not be acquired from `ShaderLibrary.bin`: {}",
				DebugName, Diagnostic);
			return {};
		}
		FRHIComputePipelineDesc Desc{};
		Desc.ComputeSpirv               = Spirv;
		Desc.PushConstantBytes          = 0u;
		Desc.UniformBindingCount        = 0u;
		Desc.SampledTextureBindingCount = Sampled;
		Desc.StorageBufferBindingCount  = StorageBuffers;
		Desc.StorageImageBindingCount   = StorageImages;
		Desc.DebugName                  = DebugName;
		const FRHIComputePipelineHandle Pipeline = Render->GetOrCreateComputePipeline(Desc);
		if (!Pipeline.IsValid())
		{
			MAHO_LOG_ERROR("Atmosphere.Ibl", "the {} pipeline creation failed", DebugName);
		}
		return Pipeline;
	};

	// The IBL buffer is bound in every kernel: the capture reads `CaptureParams`, the diffuse SH
	// kernel writes `OutIrradianceEnvMapSH[0..7]`, and keeping one descriptor shape for all four
	// pipelines is what lets them share the same `set 0` layout.
	if (!SkyCapturePipeline.IsValid())
	{
		// 1 sampled (SkyViewLut) + 2 storage images (mip 0 of both cubes) + 1 storage buffer.
		SkyCapturePipeline = Compile(KSkyCaptureProgram, "Atmosphere.Ibl.SkyCapture", 1u, 2u, 1u);
		if (!SkyCapturePipeline.IsValid())
		{
			return false;
		}
	}
	if (!DownsamplePipeline.IsValid())
	{
		DownsamplePipeline = Compile(KDownsampleProgram, "Atmosphere.Ibl.DownsampleCube", 1u, 1u, 1u);
		if (!DownsamplePipeline.IsValid())
		{
			return false;
		}
	}
	if (!PrefilterPipeline.IsValid())
	{
		PrefilterPipeline = Compile(KPrefilterProgram, "Atmosphere.Ibl.PrefilterSpecular", 1u, 1u, 1u);
		if (!PrefilterPipeline.IsValid())
		{
			return false;
		}
	}
	if (!DiffuseShPipeline.IsValid())
	{
		DiffuseShPipeline = Compile(KDiffuseShProgram, "Atmosphere.Ibl.DiffuseSh", 1u, 0u, 1u);
		if (!DiffuseShPipeline.IsValid())
		{
			return false;
		}
	}
	return true;
}

bool FAtmosphereIbl::Initialize(IRHI& Rhi, IRenderService& RenderService, const FAtmosphereIblConfig& InConfig)
{
	using namespace Maho;
	if (bInitialized)
	{
		return true;
	}
	Config = InConfig;
	bEnabled = Config.bEnable;
	if (!bEnabled)
	{
		// DEFAULT-OFF: zero textures, zero buffers, zero pipelines.
		bInitialized = false;
		return true;
	}
	Render = &RenderService;

	CubeSize = NormalizeIblCubeSize(Config.SpecularCubeSize);
	MipCount = IblCubeMipCount(CubeSize);
	BrdfWidth = (std::max)(KIblMinBrdfExtent, (std::min)(Config.BrdfLutWidth, KIblMaxBrdfExtent));
	BrdfHeight = (std::max)(KIblMinBrdfExtent, (std::min)(Config.BrdfLutHeight, KIblMaxBrdfExtent));
	Config.SpecularCubeSize = CubeSize;
	Config.BrdfLutWidth = BrdfWidth;
	Config.BrdfLutHeight = BrdfHeight;

	// ── 1) The two cubemaps (full mip chains) ─────────────────────────────────────────────────────
	FRHITextureDesc CubeDesc{};
	CubeDesc.Width     = CubeSize;
	CubeDesc.Height    = CubeSize;
	CubeDesc.MipLevels = MipCount;
	CubeDesc.Format    = ERHIFormat::R16G16B16A16_SFloat;
	CubeDesc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::Storage
		| ERHITextureUsage::TransferSrc | ERHITextureUsage::TransferDst;
	CubeDesc.Dimension = ERHITextureDimension::TextureCube;
	CubeDesc.DebugName = "Atmosphere.IblCaptureCube";
	CaptureCube = Rhi.CreateTexture(CubeDesc);
	if (!CaptureCube.IsValid())
	{
		MAHO_LOG_ERROR("Atmosphere.Ibl", "the {}x{} capture cubemap creation failed", CubeSize, CubeSize);
		Shutdown(Rhi);
		return false;
	}
	CubeDesc.DebugName = "Atmosphere.IblPrefilterCube";
	PrefilterCube = Rhi.CreateTexture(CubeDesc);
	if (!PrefilterCube.IsValid())
	{
		MAHO_LOG_ERROR("Atmosphere.Ibl", "the {}x{} prefilter cubemap creation failed", CubeSize, CubeSize);
		Shutdown(Rhi);
		return false;
	}

	// ── 2) The split-sum BRDF LUT (sampled + one non-blocking upload) ────────────────────────────
	FRHITextureDesc LutDesc{};
	LutDesc.Width     = BrdfWidth;
	LutDesc.Height    = BrdfHeight;
	LutDesc.MipLevels = 1u;
	LutDesc.Format    = ERHIFormat::R16G16_SFloat;
	// `TransferSrc` is the readback/test path: it lets a CTest pull the 128x32 table back through
	// `CopyTextureToBuffer` and grade A/B; the steady-state consumer only samples it.
	LutDesc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst
		| ERHITextureUsage::TransferSrc;
	LutDesc.DebugName = "Atmosphere.IblBrdfLut";
	BrdfLut = Rhi.CreateTexture(LutDesc);
	if (!BrdfLut.IsValid())
	{
		MAHO_LOG_ERROR("Atmosphere.Ibl", "the {}x{} BRDF LUT creation failed", BrdfWidth, BrdfHeight);
		Shutdown(Rhi);
		return false;
	}

	// ── 3) The IBL SSBO (SH output + the constant capture parameters) ────────────────────────────
	FRHIBufferDesc BufferDesc{};
	BufferDesc.SizeBytes = AtmosphereDetail::KIblBlockBytes;
	BufferDesc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst
		| ERHIBufferUsage::TransferSrc;
	BufferDesc.Memory    = ERHIMemoryUsage::CpuToGpu;
	BufferDesc.DebugName = "Atmosphere.Ibl";
	IblBuffer = Rhi.CreateBuffer(BufferDesc);
	if (!IblBuffer.IsValid())
	{
		MAHO_LOG_ERROR("Atmosphere.Ibl", "the IBL SSBO creation failed");
		Shutdown(Rhi);
		return false;
	}
	FAtmosphereIblGpuBuffer GpuBuffer{};
	FillGpuBuffer(GpuBuffer);
	if (!Rhi.UploadBuffer(IblBuffer,
			std::as_bytes(std::span<const FAtmosphereIblGpuBuffer>(&GpuBuffer, 1u))))
	{
		MAHO_LOG_ERROR("Atmosphere.Ibl", "the IBL SSBO initial upload failed");
		Shutdown(Rhi);
		return false;
	}

	// ── 4) The one-time BRDF staging buffer (kept alive until Shutdown; no steady-state upload) ─
	std::vector<std::uint16_t> Table(
		static_cast<std::size_t>(BrdfWidth) * static_cast<std::size_t>(BrdfHeight) * 2u);
	BuildPreintegratedGf(BrdfWidth, BrdfHeight, Table.data());

	FRHIBufferDesc StagingDesc{};
	StagingDesc.SizeBytes = static_cast<std::uint64_t>(Table.size() * sizeof(std::uint16_t));
	StagingDesc.Usage     = ERHIBufferUsage::TransferSrc;
	StagingDesc.Memory    = ERHIMemoryUsage::CpuToGpu;
	StagingDesc.DebugName = "Atmosphere.IblBrdfStaging";
	BrdfStaging = Rhi.CreateBuffer(StagingDesc);
	if (!BrdfStaging.IsValid())
	{
		MAHO_LOG_ERROR("Atmosphere.Ibl", "the BRDF staging buffer creation failed");
		Shutdown(Rhi);
		return false;
	}
	if (!Rhi.UploadBuffer(BrdfStaging,
			std::as_bytes(std::span<const std::uint16_t>(Table.data(), Table.size()))))
	{
		MAHO_LOG_ERROR("Atmosphere.Ibl", "the BRDF staging buffer upload failed");
		Shutdown(Rhi);
		return false;
	}

	// ── 5) The four compute pipelines ────────────────────────────────────────────────────────────
	if (!EnsurePipelines())
	{
		Shutdown(Rhi);
		return false;
	}

	Stats = FAtmosphereIblStats{};
	Stats.CubeSize     = CubeSize;
	Stats.MipCount     = MipCount;
	Stats.BrdfLutWidth  = BrdfWidth;
	Stats.BrdfLutHeight = BrdfHeight;
	bInitialized = true;
	MAHO_LOG_INFO("Atmosphere.Ibl",
		"enabled: {}x{} specular cubemap ({} mips), {}x{} split-sum BRDF LUT, SH SSBO ({} B)",
		CubeSize, CubeSize, MipCount, BrdfWidth, BrdfHeight,
		static_cast<std::uint64_t>(AtmosphereDetail::KIblBlockBytes));
	return true;
}

void FAtmosphereIbl::Shutdown(IRHI& Rhi)
{
	if (CaptureCube.IsValid())
	{
		Rhi.DestroyTexture(CaptureCube);
	}
	CaptureCube = {};
	if (PrefilterCube.IsValid())
	{
		Rhi.DestroyTexture(PrefilterCube);
	}
	PrefilterCube = {};
	if (BrdfLut.IsValid())
	{
		Rhi.DestroyTexture(BrdfLut);
	}
	BrdfLut = {};
	if (IblBuffer.IsValid())
	{
		Rhi.DestroyBuffer(IblBuffer);
	}
	IblBuffer = {};
	if (BrdfStaging.IsValid())
	{
		Rhi.DestroyBuffer(BrdfStaging);
	}
	BrdfStaging = {};

	// The pipelines live in the RENDERER's PSO cache, exactly like the Atmosphere LUT / Froxel ones:
	// clearing the handles is all this owner may do.
	SkyCapturePipeline = {};
	DownsamplePipeline  = {};
	PrefilterPipeline   = {};
	DiffuseShPipeline   = {};

	bBrdfLutUploaded   = false;
	bCaptureShaderRead = false;
	bPrefilterShaderRead = false;
	bInitialized       = false;
	Stats              = FAtmosphereIblStats{};
	CubeSize           = 0u;
	MipCount           = 0u;
	BrdfWidth          = 0u;
	BrdfHeight         = 0u;
	Render             = nullptr;
}

void FAtmosphereIbl::RecordSkyCapture(IRHICommandList& List, FRHITextureHandle SkyViewLut)
{
	if (!SkyCapturePipeline.IsValid())
	{
		return;
	}
	List.BindComputePipeline(SkyCapturePipeline);
	List.BindSampledTexture(0, SkyViewLut, ERHISamplerType::LinearClamp);
	List.BindStorageBuffer(0, IblBuffer);
	List.BindStorageTextureMip(0, CaptureCube, 0u);
	List.BindStorageTextureMip(1, PrefilterCube, 0u);
	const std::uint32_t Groups = (CubeSize + 7u) / 8u;
	List.Dispatch(Groups, Groups, 6u);
}

void FAtmosphereIbl::RecordDownsampleMip(IRHICommandList& List, std::uint32_t Mip)
{
	if (!DownsamplePipeline.IsValid() || Mip == 0u || Mip >= MipCount)
	{
		return;
	}
	const std::uint32_t MipSize = (std::max)(CubeSize >> Mip, 1u);
	const std::uint32_t Groups = (MipSize + 7u) / 8u;

	// Step A: PrefilterCube mip (m-1) -> CaptureCube mip m. `TransitionTexture` is a WHOLE-IMAGE
	// transition (`VulkanCommandList.cpp:167-186`), so the source is left in ShaderRead and only the
	// destination is moved to StorageWrite; the two are different images on purpose.
	List.TransitionTexture(CaptureCube, ERHITextureState::ShaderRead, ERHITextureState::StorageWrite);
	List.BindComputePipeline(DownsamplePipeline);
	List.BindSampledTexture(0, PrefilterCube, ERHISamplerType::LinearClamp);
	List.BindStorageBuffer(0, IblBuffer);
	List.BindStorageTextureMip(0, CaptureCube, Mip);
	List.Dispatch(Groups, Groups, 6u);
	List.TransitionTexture(CaptureCube, ERHITextureState::StorageWrite, ERHITextureState::ShaderRead);

	// Step B: CaptureCube mip (m-1) -> PrefilterCube mip m. The two chains stay identical (both
	// start from the same mip 0 and every level is the same operator applied to the same input).
	List.TransitionTexture(PrefilterCube, ERHITextureState::ShaderRead, ERHITextureState::StorageWrite);
	List.BindComputePipeline(DownsamplePipeline);
	List.BindSampledTexture(0, CaptureCube, ERHISamplerType::LinearClamp);
	List.BindStorageBuffer(0, IblBuffer);
	List.BindStorageTextureMip(0, PrefilterCube, Mip);
	List.Dispatch(Groups, Groups, 6u);
	List.TransitionTexture(PrefilterCube, ERHITextureState::StorageWrite, ERHITextureState::ShaderRead);
}

void FAtmosphereIbl::RecordPrefilter(IRHICommandList& List)
{
	if (!PrefilterPipeline.IsValid())
	{
		return;
	}
	for (std::uint32_t Mip = 0u; Mip < MipCount; ++Mip)
	{
		const std::uint32_t MipSize = (std::max)(CubeSize >> Mip, 1u);
		const std::uint32_t Groups = (MipSize + 7u) / 8u;
		List.BindComputePipeline(PrefilterPipeline);
		List.BindSampledTexture(0, CaptureCube, ERHISamplerType::LinearClamp);
		List.BindStorageBuffer(0, IblBuffer);
		List.BindStorageTextureMip(0, PrefilterCube, Mip);
		List.Dispatch(Groups, Groups, 6u);
	}
}

void FAtmosphereIbl::RecordDiffuseSh(IRHICommandList& List)
{
	if (!DiffuseShPipeline.IsValid())
	{
		return;
	}
	List.BindComputePipeline(DiffuseShPipeline);
	List.BindSampledTexture(0, CaptureCube, ERHISamplerType::LinearClamp);
	List.BindStorageBuffer(0, IblBuffer);
	// 8x8x1 = one 64-thread workgroup: the 64 uniform-sphere directions of the UE kernel.
	List.Dispatch(1u, 1u, 1u);
}

bool FAtmosphereIbl::Update(IRHI& Rhi, IRHICommandList& List, FRHITextureHandle SkyViewLut)
{
	(void)Rhi;
	if (!bEnabled)
	{
		return true; // default-off: zero GPU work
	}
	if (!bInitialized)
	{
		return false;
	}
	if (!SkyViewLut.IsValid() || !CaptureCube.IsValid() || !PrefilterCube.IsValid() || !BrdfLut.IsValid()
		|| !IblBuffer.IsValid() || !BrdfStaging.IsValid() || !SkyCapturePipeline.IsValid()
		|| !DownsamplePipeline.IsValid() || !PrefilterPipeline.IsValid() || !DiffuseShPipeline.IsValid())
	{
		return false;
	}

	// ── 1) The BRDF LUT is uploaded EXACTLY once, non-blocking ────────────────────────────────────
	// The staging buffer was filled at `Initialize`; this records one TransferDst copy inside the
	// caller's command list and then puts the LUT back in ShaderRead. No WaitIdle, no blocking
	// upload, and `GetBlockingUploadCount()` does not move.
	if (!bBrdfLutUploaded)
	{
		List.TransitionTexture(BrdfLut, ERHITextureState::Undefined, ERHITextureState::TransferDst);
		List.CopyBufferToTexture(BrdfStaging, BrdfLut, FRHITextureCopyRegion{}, 0u);
		List.TransitionTexture(BrdfLut, ERHITextureState::TransferDst, ERHITextureState::ShaderRead);
		bBrdfLutUploaded = true;
		Stats.bBrdfLutUploaded = true;
	}

	// ── 2) Capture: SkyViewLUT -> mip 0 of BOTH cubemaps ─────────────────────────────────────────
	const ERHITextureState CaptureOld = bCaptureShaderRead ? ERHITextureState::ShaderRead
		: ERHITextureState::Undefined;
	const ERHITextureState PrefilterOld = bPrefilterShaderRead ? ERHITextureState::ShaderRead
		: ERHITextureState::Undefined;
	List.TransitionTexture(CaptureCube, CaptureOld, ERHITextureState::StorageWrite);
	List.TransitionTexture(PrefilterCube, PrefilterOld, ERHITextureState::StorageWrite);
	RecordSkyCapture(List, SkyViewLut);
	List.TransitionTexture(CaptureCube, ERHITextureState::StorageWrite, ERHITextureState::ShaderRead);
	List.TransitionTexture(PrefilterCube, ERHITextureState::StorageWrite, ERHITextureState::ShaderRead);
	bCaptureShaderRead = true;
	bPrefilterShaderRead = true;

	// ── 3) Mip chain, one level at a time, ping-ponging an idempotent copy into both cubes ───────
	// Each level runs two dispatches: (Prefilter m-1 -> Capture m) and (Capture m-1 -> Prefilter m).
	// The RHI's `TransitionTexture` transitions the WHOLE image, so a dispatch may read one cube and
	// write the OTHER; the two chains stay bit-identical, and the second dispatch never samples the
	// image it stores. This is the layout-safe answer to the "one image cannot be SHADER_READ and
	// GENERAL at once" constraint that `VulkanCommandList.cpp:167-186` makes explicit.
	for (std::uint32_t Mip = 1u; Mip < MipCount; ++Mip)
	{
		RecordDownsampleMip(List, Mip);
	}

	// ── 4) Prefilter: read the complete CaptureCube chain, write the whole PrefilterCube chain ──
	List.TransitionTexture(PrefilterCube, ERHITextureState::ShaderRead, ERHITextureState::StorageWrite);
	RecordPrefilter(List);
	List.TransitionTexture(PrefilterCube, ERHITextureState::StorageWrite, ERHITextureState::ShaderRead);

	// ── 5) Diffuse SH: 64 directions -> the SSBO's `OutIrradianceEnvMapSH[0..7]` ─────────────────
	List.BufferBarrier(IblBuffer, ERHIBufferState::ShaderRead, ERHIBufferState::StorageReadWrite);
	RecordDiffuseSh(List);
	List.BufferBarrier(IblBuffer, ERHIBufferState::StorageReadWrite, ERHIBufferState::ShaderRead);

	++Stats.UpdateCount;
	Stats.bShValid = true;
	Stats.CubeSize = CubeSize;
	Stats.MipCount = MipCount;
	Stats.BrdfLutWidth = BrdfWidth;
	Stats.BrdfLutHeight = BrdfHeight;
	return true;
}

} // namespace Maho::AtmosphereDetail
