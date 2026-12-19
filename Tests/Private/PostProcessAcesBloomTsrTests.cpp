/// @file
/// @brief The long-lived contract tests for the WAVE 2C cinematic post-process chain: the
///        energy-conserving physical Bloom, the UE 5.6 64-bin histogram auto-exposure, the ACES
///        filmic 32^3 LUT color-grading bake/sample chain, true low-resolution TSR super-resolution
///        (67% -> 100%, including floor/pixel edge and disocclusion) and the project AAA quality preset.
///
/// Every GPU case boots the real headless Vulkan device, loads `ShaderLibrary.bin` (with the
/// `KShaderRevision` check) and drives `IPostProcessService::RecordPostProcess` directly, so the exact
/// SPIR-V the shipping chain runs is exercised with 0 validation errors and 0 GPU leaks.
#include "TestFramework.h"
#include "PlayerTestProcess.h"

#include <Math/IMath.h>
#include <PostProcess/IPostProcess.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <Runtime/EngineRuntime.h>
#include <Shader/IShaderProgramLibrary.h>
#include <ShaderRevision.generated.h>

// The project-side preset implementation is compiled into the test translation unit so the case
// grades the SHIPPED source (there is no test-time import library for the player executable).
#include "../../Projects/DefaultGame/App/MahoGamePlayer/Private/QualityPreset.h"
#include "../../Projects/DefaultGame/App/MahoGamePlayer/Private/QualityPreset.cpp"

// The CPU half of the post-process math, included by relative path exactly as a host cook would reach
// it: the same formulas the GPU shaders run, with no link dependency on the plugin.
#include "../../Plugins/WorldFX/PostProcess/Private/PostProcessMath.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace
{
using namespace Maho;
using namespace Maho::Test::PlayerProcess;
using namespace Maho::PostProcessDetail;

[[nodiscard]] bool Nearly(float Actual, float Expected, float Tolerance)
{
	return std::fabs(Actual - Expected) <= Tolerance;
}

[[nodiscard]] bool IsFinite(const FVec3& Value) noexcept
{
	return std::isfinite(Value.X) && std::isfinite(Value.Y) && std::isfinite(Value.Z);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Half-float / readback plumbing (the same helpers the other GPU post-process cases use)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

[[nodiscard]] std::uint16_t FloatToHalf(float Value)
{
	const std::uint32_t Bits     = std::bit_cast<std::uint32_t>(Value);
	const std::uint32_t Sign     = (Bits >> 16) & 0x8000u;
	const std::uint32_t AbsBits  = Bits & 0x7FFFFFFFu;
	if (AbsBits == 0u)
	{
		return static_cast<std::uint16_t>(Sign);
	}
	const std::int32_t  Exponent = static_cast<std::int32_t>((AbsBits >> 23) & 0xFFu) - 127;
	const std::uint32_t Mantissa = AbsBits & 0x7FFFFFu;
	if (Exponent > 15)
	{
		return static_cast<std::uint16_t>(Sign | 0x7C00u);
	}
	if (Exponent < -14)
	{
		const long Magnitude = std::lround(std::ldexp(std::fabs(Value), 24));
		if (Magnitude <= 0)
		{
			return static_cast<std::uint16_t>(Sign);
		}
		if (Magnitude >= 1024)
		{
			return static_cast<std::uint16_t>(Sign | 0x0400u);
		}
		return static_cast<std::uint16_t>(Sign | static_cast<std::uint32_t>(Magnitude));
	}
	std::uint32_t Half = (static_cast<std::uint32_t>(Exponent + 15) << 10) | (Mantissa >> 13);
	const std::uint32_t Remainder = Mantissa & 0x1FFFu;
	if (Remainder > 0x1000u || (Remainder == 0x1000u && (Half & 1u) != 0u))
	{
		++Half;
	}
	return static_cast<std::uint16_t>(Sign | Half);
}

[[nodiscard]] float HalfToFloat(std::uint16_t Half)
{
	const std::uint32_t Sign = static_cast<std::uint32_t>(Half & 0x8000u) << 16;
	const std::uint32_t Exponent = static_cast<std::uint32_t>((Half >> 10) & 0x1Fu);
	const std::uint32_t Mantissa = static_cast<std::uint32_t>(Half & 0x3FFu);
	if (Exponent == 0u)
	{
		if (Mantissa == 0u)
		{
			return std::bit_cast<float>(Sign);
		}
		const float Subnormal = static_cast<float>(std::ldexp(static_cast<float>(Mantissa), -24));
		return Sign != 0u ? -Subnormal : Subnormal;
	}
	const std::uint32_t Bits = (Exponent == 0x1Fu)
		? (Sign | 0x7F800000u | (Mantissa << 13))
		: (Sign | ((Exponent + 112u) << 23) | (Mantissa << 13));
	return std::bit_cast<float>(Bits);
}

[[nodiscard]] bool UploadColor(IRHI& Rhi, FRHITextureHandle Texture, std::uint32_t Width,
	std::uint32_t Height, std::span<const FVec3> Colors)
{
	const std::size_t Count = static_cast<std::size_t>(Width) * static_cast<std::size_t>(Height);
	if (Colors.size() < Count)
	{
		return false;
	}
	std::vector<std::uint16_t> Half(Count * 4u);
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		const FVec3& Color = Colors[Index];
		Half[(Index * 4u) + 0u] = FloatToHalf(Color.X);
		Half[(Index * 4u) + 1u] = FloatToHalf(Color.Y);
		Half[(Index * 4u) + 2u] = FloatToHalf(Color.Z);
		Half[(Index * 4u) + 3u] = FloatToHalf(1.0f);
	}
	return Rhi.UploadTexture(Texture,
		std::as_bytes(std::span<const std::uint16_t>(Half.data(), Half.size())));
}

[[nodiscard]] bool UploadDepth(IRHI& Rhi, FRHITextureHandle Texture, std::uint32_t Width,
	std::uint32_t Height, std::span<const float> Depths)
{
	if (Depths.size() < static_cast<std::size_t>(Width) * static_cast<std::size_t>(Height))
	{
		return false;
	}
	return Rhi.UploadTexture(Texture,
		std::as_bytes(std::span<const float>(Depths.data(), Depths.size())));
}

[[nodiscard]] bool UploadVelocity(IRHI& Rhi, FRHITextureHandle Texture, std::uint32_t Width,
	std::uint32_t Height, std::span<const FVec2> Velocities)
{
	const std::size_t Count = static_cast<std::size_t>(Width) * static_cast<std::size_t>(Height);
	if (Velocities.size() < Count)
	{
		return false;
	}
	std::vector<std::uint16_t> Half(Count * 2u);
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		Half[(Index * 2u) + 0u] = FloatToHalf(Velocities[Index].X);
		Half[(Index * 2u) + 1u] = FloatToHalf(Velocities[Index].Y);
	}
	return Rhi.UploadTexture(Texture,
		std::as_bytes(std::span<const std::uint16_t>(Half.data(), Half.size())),
		FRHITextureCopyRegion{}, ERHITextureState::ShaderRead);
}

[[nodiscard]] std::vector<FVec3> DecodeHistory(std::span<const std::byte> Bytes,
	std::uint32_t Width, std::uint32_t Height)
{
	std::vector<FVec3> Pixels(static_cast<std::size_t>(Width) * static_cast<std::size_t>(Height));
	for (std::size_t Index = 0; Index < Pixels.size(); ++Index)
	{
		const std::byte* Pixel = Bytes.data() + (Index * 8u);
		std::uint16_t Half[4] = {};
		for (std::size_t Channel = 0; Channel < 4u; ++Channel)
		{
			std::memcpy(&Half[Channel], Pixel + (Channel * 2u), sizeof(Half[Channel]));
		}
		Pixels[Index] = FVec3{ HalfToFloat(Half[0]), HalfToFloat(Half[1]), HalfToFloat(Half[2]) };
	}
	return Pixels;
}

[[nodiscard]] bool WaitForEpoch(IRHI& Rhi, std::uint64_t Epoch)
{
	if (Epoch == 0u)
	{
		return false;
	}
	const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
	do
	{
		if (!Rhi.PollFrameEpochs())
		{
			return false;
		}
		if (Rhi.IsFrameEpochComplete(Epoch))
		{
			return true;
		}
		std::this_thread::yield();
	} while (std::chrono::steady_clock::now() < Deadline);
	return false;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The real headless-Vulkan fixture
// ══════════════════════════════════════════════════════════════════════════════════════════════════

struct FGpuFixture
{
	FEngineRuntime       Runtime;
	IRHI*                Rhi = nullptr;
	IRenderService*      Render = nullptr;
	IPostProcessService* Post = nullptr;
	FRHITextureHandle    Scene{};
	FRHITextureHandle    Depth{};
	FRHITextureHandle    Velocity{};
	FRHITextureHandle    Ldr{};
	FRHIBufferHandle     HistoryRead{};
	FRHIBufferHandle     LdrRead{};
	FRHIBufferHandle     ExposureRead{};
	FPostProcessExposureState Exposure{};
	std::uint32_t        OutWidth = 0;
	std::uint32_t        OutHeight = 0;
	std::uint32_t        InWidth = 0;
	std::uint32_t        InHeight = 0;
	std::uint32_t        SlotCursor = 0;
	bool                 bLowRes = false;
	bool                 bLdrInitialized = false;
	std::string          Error;

	bool Start(::Maho::Test::FCaseContext& Context, std::uint32_t InOutW, std::uint32_t InOutH,
		const FPostProcessParams& Params, bool bLowResInput)
	{
		OutWidth = InOutW;
		OutHeight = InOutH;
		bLowRes = bLowResInput;
		if (bLowRes)
		{
			const FPostProcessExtent Extent = PostProcessTsrInternalExtent(OutWidth, OutHeight,
				Params.Tsr.RenderScale);
			InWidth = Extent.Width;
			InHeight = Extent.Height;
		}
		else
		{
			InWidth = OutWidth;
			InHeight = OutHeight;
		}
		FEngineConfig Config;
		Config.NumWorkers = 2;
		Config.FramesInFlight = 2;
		Config.StartupModules = { "Paths", "Config", "Log", "Platform", "ShaderProgram", "RHI",
			"Render", "PostProcess" };
		if (!Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config))
		{
			return false;
		}
		Rhi = GetRHI();
		Render = GetRenderService();
		Post = GetService<IPostProcessService>();
		auto* Pool = Runtime.GetWorkerPool();
		auto* Library = GetShaderProgramLibrary();
		if (Rhi == nullptr || Render == nullptr || Post == nullptr || Pool == nullptr
			|| Library == nullptr)
		{
			return false;
		}
		const auto ShaderPath = GetExecutableDirectory() / "ShaderLibrary.bin";
		if (!Library->LoadLibraryFromFile(WideToUtf8(ShaderPath.wstring()), KShaderRevision, &Error))
		{
			return false;
		}
		if (!Rhi->InitializeForPlatform(2, Pool->GetParallelSlotCount()) || !Rhi->IsHeadless())
		{
			return false;
		}
		if (!Render->Initialize(*Pool, 2))
		{
			return false;
		}
		FPostProcessConfig PConfig;
		PConfig.InitialWidth = OutWidth;
		PConfig.InitialHeight = OutHeight;
		PConfig.Params = Params;
		if (!Post->Initialize(PConfig))
		{
			return false;
		}

		FRHITextureDesc SceneDesc{};
		SceneDesc.Width = InWidth;
		SceneDesc.Height = InHeight;
		SceneDesc.MipLevels = 1;
		SceneDesc.Format = ERHIFormat::R16G16B16A16_SFloat;
		SceneDesc.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
		SceneDesc.DebugName = "PostProcessAcesBloomTsrTest.Scene";
		Scene = Rhi->CreateTexture(SceneDesc);
		if (!Scene.IsValid())
		{
			return false;
		}

		FRHITextureDesc DepthDesc{};
		DepthDesc.Width = InWidth;
		DepthDesc.Height = InHeight;
		DepthDesc.MipLevels = 1;
		DepthDesc.Format = ERHIFormat::R32_SFloat;
		DepthDesc.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
		DepthDesc.DebugName = "PostProcessAcesBloomTsrTest.Depth";
		Depth = Rhi->CreateTexture(DepthDesc);
		if (!Depth.IsValid())
		{
			return false;
		}

		FRHITextureDesc VelocityDesc{};
		VelocityDesc.Width = InWidth;
		VelocityDesc.Height = InHeight;
		VelocityDesc.MipLevels = 1;
		VelocityDesc.Format = ERHIFormat::R16G16_SFloat;
		VelocityDesc.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
		VelocityDesc.DebugName = "PostProcessAcesBloomTsrTest.Velocity";
		Velocity = Rhi->CreateTexture(VelocityDesc);
		if (!Velocity.IsValid())
		{
			return false;
		}

		FRHITextureDesc LdrDesc{};
		LdrDesc.Width = OutWidth;
		LdrDesc.Height = OutHeight;
		LdrDesc.MipLevels = 1;
		LdrDesc.Format = ERHIFormat::R8G8B8A8_UNorm;
		LdrDesc.Usage = ERHITextureUsage::ColorAttachment | ERHITextureUsage::TransferSrc;
		LdrDesc.DebugName = "PostProcessAcesBloomTsrTest.Ldr";
		Ldr = Rhi->CreateTexture(LdrDesc);
		if (!Ldr.IsValid())
		{
			return false;
		}

		FRHIBufferDesc ReadDesc{};
		ReadDesc.SizeBytes = static_cast<std::uint64_t>(OutWidth) * static_cast<std::uint64_t>(OutHeight) * 8u;
		ReadDesc.Usage = ERHIBufferUsage::TransferDst;
		ReadDesc.Memory = ERHIMemoryUsage::GpuToCpu;
		ReadDesc.DebugName = "PostProcessAcesBloomTsrTest.HistoryReadback";
		HistoryRead = Rhi->CreateBuffer(ReadDesc);
		if (!HistoryRead.IsValid())
		{
			return false;
		}

		FRHIBufferDesc LdrReadDesc{};
		LdrReadDesc.SizeBytes = static_cast<std::uint64_t>(OutWidth) * static_cast<std::uint64_t>(OutHeight) * 4u;
		LdrReadDesc.Usage = ERHIBufferUsage::TransferDst;
		LdrReadDesc.Memory = ERHIMemoryUsage::GpuToCpu;
		LdrReadDesc.DebugName = "PostProcessAcesBloomTsrTest.LdrReadback";
		LdrRead = Rhi->CreateBuffer(LdrReadDesc);
		if (!LdrRead.IsValid())
		{
			return false;
		}

		FRHIBufferDesc ExposureDesc{};
		ExposureDesc.SizeBytes = sizeof(FPostProcessExposureState);
		ExposureDesc.Usage = ERHIBufferUsage::TransferDst;
		ExposureDesc.Memory = ERHIMemoryUsage::GpuToCpu;
		ExposureDesc.DebugName = "PostProcessAcesBloomTsrTest.ExposureReadback";
		ExposureRead = Rhi->CreateBuffer(ExposureDesc);
		return ExposureRead.IsValid();
	}

	[[nodiscard]] bool RunFrame(const FPostProcessFrameDesc& InDesc,
		std::span<const FVec3> Colors, std::span<const float> Depths,
		std::span<const FVec2> Velocities, std::vector<FVec3>* OutHistory,
		std::vector<std::uint8_t>* OutLdr)
	{
		if (!UploadColor(*Rhi, Scene, InWidth, InHeight, Colors)
			|| !UploadDepth(*Rhi, Depth, InWidth, InHeight, Depths)
			|| !UploadVelocity(*Rhi, Velocity, InWidth, InHeight, Velocities))
		{
			return false;
		}
		const std::uint32_t Slot = SlotCursor % 2u;
		++SlotCursor;
		if (!Rhi->BeginFrameSlot(Slot))
		{
			return false;
		}
		IRHICommandList* List = Rhi->AcquireCommandList(Slot, 0);
		if (List == nullptr)
		{
			return false;
		}
		List->Begin();
		if (!bLdrInitialized)
		{
			List->TransitionTexture(Ldr, ERHITextureState::Undefined,
				ERHITextureState::ColorAttachment);
			bLdrInitialized = true;
		}
		FPostProcessFrameDesc Desc = InDesc;
		Desc.SceneColor = Scene;
		Desc.LdrColor = Ldr;
		Desc.LdrFormat = ERHIFormat::R8G8B8A8_UNorm;
		Desc.DepthTexture = Depth;
		Desc.VelocityTexture = Velocity;
		Desc.Width = OutWidth;
		Desc.Height = OutHeight;
		if (bLowRes)
		{
			Desc.TsrInternalColor = Scene;
			Desc.TsrInternalWidth = InWidth;
			Desc.TsrInternalHeight = InHeight;
		}
		if (!Post->RecordPostProcess(*Rhi, *List, Desc))
		{
			List->FailRecording();
			List->End();
			return false;
		}
		if (OutHistory != nullptr)
		{
			const bool bTsr = Post->GetParams().AntiAliasingType == EAntiAliasingType::Tsr;
			const FRHITextureHandle History = bTsr ? Post->GetTsrColorTexture()
				: Post->GetTaaColorTexture();
			if (!History.IsValid())
			{
				List->FailRecording();
				List->End();
				return false;
			}
			List->TransitionTexture(History, ERHITextureState::ShaderRead,
				ERHITextureState::TransferSrc);
			List->CopyTextureToBuffer(History, HistoryRead);
			List->TransitionTexture(History, ERHITextureState::TransferSrc,
				ERHITextureState::ShaderRead);
		}
		// Read the persistent exposure row (the module leaves it in ShaderRead); this is the only
		// CPU-visible state of the GPU-closed auto-exposure loop.
		const FRHIBufferHandle ExposureBuffer = Post->GetExposureBuffer();
		if (ExposureBuffer.IsValid())
		{
			List->BufferBarrier(ExposureBuffer, ERHIBufferState::ShaderRead,
				ERHIBufferState::TransferSrc);
			List->CopyBuffer(ExposureBuffer, ExposureRead, sizeof(FPostProcessExposureState));
			List->BufferBarrier(ExposureBuffer, ERHIBufferState::TransferSrc,
				ERHIBufferState::ShaderRead);
		}
		if (OutLdr != nullptr)
		{
			List->TransitionTexture(Ldr, ERHITextureState::ColorAttachment,
				ERHITextureState::TransferSrc);
			List->CopyTextureToBuffer(Ldr, LdrRead);
			List->TransitionTexture(Ldr, ERHITextureState::TransferSrc,
				ERHITextureState::ColorAttachment);
		}
		List->End();

		const FRHICommandListHandle Handle = List->GetHandle();
		FRHIFrameReceipt Receipt{};
		if (!Rhi->SubmitFrameAndPresent(Slot,
				std::span<const FRHICommandListHandle>(&Handle, 1), {}, &Receipt))
		{
			return false;
		}
		if (!WaitForEpoch(*Rhi, Receipt.Epoch))
		{
			return false;
		}
		if (ExposureRead.IsValid())
		{
			if (!Rhi->ReadbackBuffer(ExposureRead,
					std::as_writable_bytes(std::span<FPostProcessExposureState>(&Exposure, 1))))
			{
				return false;
			}
		}
		if (OutHistory != nullptr)
		{
			std::vector<std::byte> Bytes(static_cast<std::size_t>(OutWidth)
				* static_cast<std::size_t>(OutHeight) * 8u);
			if (!Rhi->ReadbackBuffer(HistoryRead, std::as_writable_bytes(std::span(Bytes))))
			{
				return false;
			}
			*OutHistory = DecodeHistory(Bytes, OutWidth, OutHeight);
		}
		if (OutLdr != nullptr)
		{
			OutLdr->resize(static_cast<std::size_t>(OutWidth) * static_cast<std::size_t>(OutHeight) * 4u);
			if (!Rhi->ReadbackBuffer(LdrRead, std::as_writable_bytes(std::span(*OutLdr))))
			{
				return false;
			}
		}
		return true;
	}

	void Stop(::Maho::Test::FCaseContext& Context)
	{
		if (Rhi != nullptr)
		{
			for (const FRHITextureHandle Texture : { Scene, Depth, Velocity, Ldr })
			{
				if (Texture.IsValid())
				{
					Rhi->DestroyTexture(Texture);
				}
			}
			for (const FRHIBufferHandle Buffer : { HistoryRead, LdrRead, ExposureRead })
			{
				if (Buffer.IsValid())
				{
					Rhi->DestroyBuffer(Buffer);
				}
			}
		}
		Scene = {};
		Depth = {};
		Velocity = {};
		Ldr = {};
		HistoryRead = {};
		LdrRead = {};
		ExposureRead = {};
		if (Post != nullptr)
		{
			Post->Shutdown();
		}
		if (Render != nullptr)
		{
			Render->Shutdown();
		}
		if (Rhi != nullptr)
		{
			MAHO_TEST_CHECK(Context, Rhi->GetLiveResourceCount() == 0);
			Rhi->ShutdownDevice();
			MAHO_TEST_CHECK(Context, Rhi->GetLastReclaimedLeakCount() == 0);
			MAHO_TEST_CHECK(Context, Rhi->GetValidationErrorCount() == 0);
			MAHO_TEST_CHECK(Context, Rhi->GetValidationWarningCount() == 0);
		}
	}
};

[[nodiscard]] FVec3 LdrPixel(const std::vector<std::uint8_t>& Bytes, std::uint32_t Width,
	std::uint32_t X, std::uint32_t Y)
{
	const std::size_t Index = ((static_cast<std::size_t>(Y) * Width) + X) * 4u;
	return FVec3{ static_cast<float>(Bytes[Index + 0u]) / 255.0f,
		static_cast<float>(Bytes[Index + 1u]) / 255.0f,
		static_cast<float>(Bytes[Index + 2u]) / 255.0f };
}

[[nodiscard]] float LdrLuma(const std::vector<std::uint8_t>& Bytes, std::uint32_t Width,
	std::uint32_t X, std::uint32_t Y)
{
	const FVec3 Pixel = LdrPixel(Bytes, Width, X, Y);
	return 0.2126f * Pixel.X + 0.7152f * Pixel.Y + 0.0722f * Pixel.Z;
}

[[nodiscard]] double MeanLdrLuma(const std::vector<std::uint8_t>& Bytes, std::uint32_t Width,
	std::uint32_t Height)
{
	double Sum = 0.0;
	for (std::uint32_t Y = 0; Y < Height; ++Y)
	{
		for (std::uint32_t X = 0; X < Width; ++X)
		{
			Sum += static_cast<double>(LdrLuma(Bytes, Width, X, Y));
		}
	}
	return Sum / (static_cast<double>(Width) * static_cast<double>(Height));
}

[[nodiscard]] FPostProcessParams MakeNonTemporalParams()
{
	FPostProcessParams Params;
	Params.bEnableBloom = false;
	Params.bEnableFxaa = false;
	Params.bAutoExposure = false;
	Params.bEnablePhysicalBloom = false;
	Params.ManualEV100 = 0.0f;
	Params.ExposureCompensation = 1.0f;
	Params.ToneMapper = EToneMapperType::ReinhardExtended;
	Params.WhitePoint = 64.0f;
	Params.DitherStrength = 0.0f;
	Params.AntiAliasingType = EAntiAliasingType::Fxaa;
	Params.bUseAcesColorGradingLut = false;
	Params.bEnableFilmCurve = false;
	return Params;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) Physical Bloom: energy conservation + spread (0 NaN/Inf implied by finite exposure and output)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void PhysicalBloomEnergyAndSpread(::Maho::Test::FCaseContext& Context)
{
	constexpr std::uint32_t Width = 64u;
	constexpr std::uint32_t Height = 64u;
	const std::size_t PixelCount = static_cast<std::size_t>(Width) * Height;

	// The uniform mid-grey runs at a manual 16x exposure so the UE `saturate((L*E - T)*0.5)` prefilter is
	// the exact identity (0.18 * 16 = 2.88 stops above the threshold), which is the configuration the
	// energy-conservation invariant is stated for.
	FPostProcessParams Base = MakeNonTemporalParams();
	Base.ManualEV100 = -4.0f;
	Base.bEnablePhysicalBloom = true;
	Base.BloomThreshold = 0.0f;
	Base.BloomKnee = 0.5f;
	Base.BloomScatter = 0.65f;
	Base.bBloomExposureThreshold = true;

	FGpuFixture Fixture;
	MAHO_TEST_REQUIRE_MSG(Context, Fixture.Start(Context, Width, Height, Base, false), Fixture.Error);

	std::vector<FVec3> Colors(PixelCount, FVec3{ 0.18f, 0.18f, 0.18f });
	std::vector<float> Depths(PixelCount, 0.5f);
	std::vector<FVec2> Velocities(PixelCount, FVec2{ 0.0f, 0.0f });
	std::vector<std::uint8_t> NoBloom;
	std::vector<std::uint8_t> PhysicalBloom;
	std::vector<std::uint8_t> AdditiveBloom;

	// Establish the persistent exposure row first (frame 0 snaps to 16x; the prefilter reads the
	// PREVIOUS frame's exposure, so the comparison frames run after that snap).
	{
		FPostProcessFrameDesc Desc{};
		Desc.DeltaTimeSeconds = 1.0f / 60.0f;
		MAHO_TEST_REQUIRE_MSG(Context, Fixture.RunFrame(Desc, Colors, Depths, Velocities, nullptr, nullptr),
			"the exposure warm-up frame failed");
		MAHO_TEST_CHECK_MSG(Context, Nearly(Fixture.Exposure.Exposure, 16.0f, 0.2f),
			std::format("manual 16x exposure not applied, got {}", Fixture.Exposure.Exposure));
	}

	// (a) No Bloom: the bloom target is the 1x1 black fallback, the composite is the scene itself.
	{
		FPostProcessParams Params = Base;
		Params.bEnableBloom = false;
		Fixture.Post->SetParams(Params);
		FPostProcessFrameDesc Desc{};
		Desc.DeltaTimeSeconds = 1.0f / 60.0f;
		for (int Frame = 0; Frame < 2; ++Frame)
		{
			MAHO_TEST_REQUIRE_MSG(Context,
				Fixture.RunFrame(Desc, Colors, Depths, Velocities, nullptr, &NoBloom),
				"the no-bloom frame failed");
		}
	}

	// (b) Energy-conserving physical Bloom: with the prefilter equal to its input the composite
	// `Scene * (1 - f) + Bloom * f` must reproduce the no-bloom image exactly.
	{
		FPostProcessParams Params = Base;
		Params.bEnableBloom = true;
		Params.bEnablePhysicalBloom = true;
		Params.BloomIntensity = 0.5f;
		Params.BloomScatter = 0.65f;
		Params.BloomThreshold = 0.0f;
		Fixture.Post->SetParams(Params);
		FPostProcessFrameDesc Desc{};
		Desc.DeltaTimeSeconds = 1.0f / 60.0f;
		for (int Frame = 0; Frame < 2; ++Frame)
		{
			MAHO_TEST_REQUIRE_MSG(Context,
				Fixture.RunFrame(Desc, Colors, Depths, Velocities, nullptr, &PhysicalBloom),
				"the physical-bloom frame failed");
		}
	}

	const double NoBloomEnergy = MeanLdrLuma(NoBloom, Width, Height);
	const double PhysicalEnergy = MeanLdrLuma(PhysicalBloom, Width, Height);
	const double RelativeError = std::fabs(PhysicalEnergy - NoBloomEnergy)
		/ (std::max)(NoBloomEnergy, 1.0e-6);
	MAHO_TEST_CHECK_MSG(Context, RelativeError < 0.02,
		std::format("physical Bloom changed the total image energy by {:.4f} (no-bloom {:.5f}, physical "
			"{:.5f})", RelativeError, NoBloomEnergy, PhysicalEnergy));
	MAHO_TEST_CHECK_MSG(Context, std::isfinite(Fixture.Exposure.Exposure)
			&& std::isfinite(Fixture.Exposure.LogExposure),
		"the exposure state must stay finite");

	// (c) The legacy additive pyramid must brighten the same image -- the invariant the physical path
	// replaces. If this ever stops being true the comparison above proves nothing.
	{
		FPostProcessParams Params = Base;
		Params.bEnableBloom = true;
		Params.bEnablePhysicalBloom = false;
		Params.BloomIntensity = 0.5f;
		Params.BloomThreshold = 0.0f;
		Params.BloomKnee = 0.5f;
		Fixture.Post->SetParams(Params);
		FPostProcessFrameDesc Desc{};
		Desc.DeltaTimeSeconds = 1.0f / 60.0f;
		for (int Frame = 0; Frame < 2; ++Frame)
		{
			MAHO_TEST_REQUIRE_MSG(Context,
				Fixture.RunFrame(Desc, Colors, Depths, Velocities, nullptr, &AdditiveBloom),
				"the legacy additive-bloom frame failed");
		}
	}
	const double AdditiveEnergy = MeanLdrLuma(AdditiveBloom, Width, Height);
	MAHO_TEST_CHECK_MSG(Context, AdditiveEnergy > PhysicalEnergy * 1.02,
		std::format("the legacy additive Bloom was expected to brighten the frame (physical {:.5f}, "
			"additive {:.5f})", PhysicalEnergy, AdditiveEnergy));

	// (d) A centred 4x4 bright pulse must produce a real, monotonically decaying halo around it.
	std::vector<FVec3> Spot(PixelCount, FVec3{ 0.0f, 0.0f, 0.0f });
	for (std::uint32_t Y = 30u; Y <= 33u; ++Y)
	{
		for (std::uint32_t X = 30u; X <= 33u; ++X)
		{
			Spot[(static_cast<std::size_t>(Y) * Width) + X] = FVec3{ 20.0f, 20.0f, 20.0f };
		}
	}
	std::vector<std::uint8_t> SpotNoBloom;
	std::vector<std::uint8_t> SpotBloom;
	{
		FPostProcessParams Params = Base;
		Params.ManualEV100 = 0.0f;
		Params.bEnableBloom = false;
		Params.bEnablePhysicalBloom = true;
		Fixture.Post->SetParams(Params);
		FPostProcessFrameDesc Desc{};
		Desc.DeltaTimeSeconds = 1.0f / 60.0f;
		for (int Frame = 0; Frame < 2; ++Frame)
		{
			MAHO_TEST_REQUIRE_MSG(Context,
				Fixture.RunFrame(Desc, Spot, Depths, Velocities, nullptr, &SpotNoBloom),
				"the no-bloom spot frame failed");
		}
	}
	{
		FPostProcessParams Params = Base;
		Params.ManualEV100 = 0.0f;
		Params.bEnableBloom = true;
		Params.bEnablePhysicalBloom = true;
		Params.BloomIntensity = 0.5f;
		Params.BloomScatter = 0.65f;
		Params.BloomThreshold = 0.0f;
		Fixture.Post->SetParams(Params);
		FPostProcessFrameDesc Desc{};
		Desc.DeltaTimeSeconds = 1.0f / 60.0f;
		for (int Frame = 0; Frame < 2; ++Frame)
		{
			MAHO_TEST_REQUIRE_MSG(Context,
				Fixture.RunFrame(Desc, Spot, Depths, Velocities, nullptr, &SpotBloom),
				"the physical-bloom spot frame failed");
		}
	}

	// Radial ring means around the pulse (Euclidean radius from the image centre).
	constexpr float CentreX = 32.0f;
	constexpr float CentreY = 32.0f;
	std::array<double, 9> RingBloom{};
	std::array<std::uint32_t, 9> RingCount{};
	for (std::uint32_t Y = 0; Y < Height; ++Y)
	{
		for (std::uint32_t X = 0; X < Width; ++X)
		{
			const float DX = (static_cast<float>(X) + 0.5f) - CentreX;
			const float DY = (static_cast<float>(Y) + 0.5f) - CentreY;
			const float Radius = std::sqrt((DX * DX) + (DY * DY));
			const std::uint32_t Bin = static_cast<std::uint32_t>(Radius) - 3u;
			if (Radius >= 3.0f && Bin < 9u)
			{
				RingBloom[Bin] += static_cast<double>(LdrLuma(SpotBloom, Width, X, Y));
				++RingCount[Bin];
			}
		}
	}
	for (std::size_t Index = 0; Index < RingBloom.size(); ++Index)
	{
		if (RingCount[Index] == 0u)
		{
			MAHO_TEST_CHECK_MSG(Context, false, "empty bloom ring -- test geometry is wrong");
			continue;
		}
		RingBloom[Index] /= static_cast<double>(RingCount[Index]);
	}
	MAHO_TEST_CHECK_MSG(Context, RingBloom[0] > 0.004,
		std::format("the 4x4 pulse must bleed into the first halo ring, got {:.5f}", RingBloom[0]));
	for (std::size_t Index = 1; Index < RingBloom.size(); ++Index)
	{
		MAHO_TEST_CHECK_MSG(Context, RingBloom[Index] <= RingBloom[Index - 1] + 0.003,
			std::format("the bloom halo must decay monotonically: ring {} {:.5f} > ring {} {:.5f}",
				Index, RingBloom[Index], Index - 1, RingBloom[Index - 1]));
	}
	MAHO_TEST_CHECK_MSG(Context, RingBloom.back() < RingBloom[0] * 0.90,
		std::format("the halo must decay with radius (inner {:.5f}, outer {:.5f})", RingBloom[0],
			RingBloom.back()));
	// The no-bloom frame has no halo at all away from the 4x4 pulse.
	double NoBloomRing = 0.0;
	std::uint32_t NoBloomCount = 0;
	for (std::uint32_t Y = 0; Y < Height; ++Y)
	{
		for (std::uint32_t X = 0; X < Width; ++X)
		{
			const float DX = (static_cast<float>(X) + 0.5f) - CentreX;
			const float DY = (static_cast<float>(Y) + 0.5f) - CentreY;
			const float Radius = std::sqrt((DX * DX) + (DY * DY));
			if (Radius >= 3.0f && Radius < 5.0f)
			{
				NoBloomRing += static_cast<double>(LdrLuma(SpotNoBloom, Width, X, Y));
				++NoBloomCount;
			}
		}
	}
	NoBloomRing /= static_cast<double>((std::max)(NoBloomCount, 1u));
	MAHO_TEST_CHECK_MSG(Context, RingBloom[0] > NoBloomRing + 0.004,
		std::format("the halo must be produced by Bloom (no-bloom ring {:.5f}, bloom ring {:.5f})",
			NoBloomRing, RingBloom[0]));

	// (e) Karis anti-flicker: a single extreme outlier must stay finite and must not blow the halo up.
	std::vector<FVec3> Spike(PixelCount, FVec3{ 0.0f, 0.0f, 0.0f });
	Spike[(31u * Width) + 31u] = FVec3{ 64000.0f, 64000.0f, 64000.0f };
	std::vector<std::uint8_t> SpikeBloom;
	{
		FPostProcessParams Params = Base;
		Params.ManualEV100 = 0.0f;
		Params.bEnableBloom = true;
		Params.bEnablePhysicalBloom = true;
		Params.BloomIntensity = 0.5f;
		Params.BloomScatter = 0.65f;
		Params.BloomThreshold = 0.0f;
		Fixture.Post->SetParams(Params);
		FPostProcessFrameDesc Desc{};
		Desc.DeltaTimeSeconds = 1.0f / 60.0f;
		for (int Frame = 0; Frame < 2; ++Frame)
		{
			MAHO_TEST_REQUIRE_MSG(Context,
				Fixture.RunFrame(Desc, Spike, Depths, Velocities, nullptr, &SpikeBloom),
				"the Karis spike frame failed");
		}
	}
	bool SpikeFinite = true;
	double SpikeSum = 0.0;
	for (std::uint32_t Y = 0; Y < Height; ++Y)
	{
		for (std::uint32_t X = 0; X < Width; ++X)
		{
			const FVec3 Pixel = LdrPixel(SpikeBloom, Width, X, Y);
			SpikeFinite = SpikeFinite && std::isfinite(Pixel.X) && std::isfinite(Pixel.Y)
				&& std::isfinite(Pixel.Z);
			SpikeSum += static_cast<double>(LdrLuma(SpikeBloom, Width, X, Y));
		}
	}
	MAHO_TEST_CHECK(Context, SpikeFinite);
	MAHO_TEST_CHECK_MSG(Context, std::isfinite(SpikeSum) && SpikeSum > 0.0,
		"the 64000-nit outlier must not produce NaN/Inf anywhere in the chain");

	Fixture.Stop(Context);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) UE 5.6 histogram auto-exposure: snap, asymmetric adaptation, EV window, CPU mirror
// ══════════════════════════════════════════════════════════════════════════════════════════════════

[[nodiscard]] FPostProcessParams MakeUeExposureParams()
{
	FPostProcessParams Params = MakeNonTemporalParams();
	Params.bAutoExposure = true;
	Params.bUseUeEyeAdaptation = true;
	Params.KeyValue = 0.18f;
	Params.LowPercent = 0.10f;
	Params.HighPercent = 0.95f;
	Params.AdaptSpeedUp = 3.0f;
	Params.AdaptSpeedDown = 1.5f;
	Params.EyeAdaptationStartDistance = 1.5f;
	Params.MinEV100 = -4.0f;
	Params.MaxEV100 = 12.0f;
	Params.ExposureCompensation = 1.0f;
	Params.BlackHistogramBucketInfluence = 0.0f;
	Params.MinLogLuminance = -12.0f;
	Params.MaxLogLuminance = 16.0f;
	return Params;
}

void HistogramAutoExposureConvergence(::Maho::Test::FCaseContext& Context)
{
	constexpr std::uint32_t Width = 64u;
	constexpr std::uint32_t Height = 64u;
	const std::size_t PixelCount = static_cast<std::size_t>(Width) * Height;

	FPostProcessParams Params = MakeUeExposureParams();
	FGpuFixture Fixture;
	MAHO_TEST_REQUIRE_MSG(Context, Fixture.Start(Context, Width, Height, Params, false), Fixture.Error);

	const std::vector<float> Depths(PixelCount, 0.5f);
	const std::vector<FVec2> Velocities(PixelCount, FVec2{ 0.0f, 0.0f });
	const std::vector<FVec3> Dark(PixelCount, FVec3{ 0.02f, 0.02f, 0.02f });
	const std::vector<FVec3> Bright(PixelCount, FVec3{ 20.0f, 20.0f, 20.0f });

	// CPU-mirror sanity for the black bucket: a zero-luminance sample lands in bucket 0 and its weight
	// is scaled by `BlackHistogramBucketInfluence`.
	{
		const FUeHistogramContribution Excluded = UeHistogramWeights(0.0f, -12.0f, 16.0f, 64u, 0.0f);
		const FUeHistogramContribution Included = UeHistogramWeights(0.0f, -12.0f, 16.0f, 64u, 1.0f);
		MAHO_TEST_CHECK(Context, Excluded.Bucket0 == 0u && Excluded.Weight0 == 0.0f);
		MAHO_TEST_CHECK(Context, Included.Bucket0 == 0u && Nearly(Included.Weight0, 1.0f, 1.0e-6f));
		MAHO_TEST_CHECK(Context, UeHistogramFixedWeight(0.3f) == 77u);
	}
	// A one-bin-per-luminance two-bucket distribution must reproduce the log2 of that luminance.
	{
		const FUeHistogramContribution C = UeHistogramWeights(0.02f, -12.0f, 16.0f, 64u, 0.0f);
		std::array<std::uint32_t, 64> Bins{};
		Bins[C.Bucket0] = UeHistogramFixedWeight(C.Weight0) * 100u;
		Bins[C.Bucket1] += UeHistogramFixedWeight(C.Weight1) * 100u;
		float AverageLog = 0.0f;
		MAHO_TEST_CHECK(Context, UeHistogramAverageLogLuminance(Bins, -12.0f, 16.0f, 0.0f, 1.0f,
			AverageLog));
		MAHO_TEST_CHECK_MSG(Context, Nearly(AverageLog, std::log2(0.02f), 0.02f),
			std::format("UE histogram average log2 mismatch: {}", AverageLog));
	}

	// ── Frame 0 / 1: first frame snap on a dark scene, then the bright scene's target. ──────────────
	FPostProcessFrameDesc Desc{};
	Desc.DeltaTimeSeconds = 1.0f / 60.0f;
	Desc.bResetExposure = true;
	MAHO_TEST_REQUIRE_MSG(Context,
		Fixture.RunFrame(Desc, Dark, Depths, Velocities, nullptr, nullptr),
		"the dark snap frame failed");
	const float DarkTarget = Fixture.Exposure.Exposure;
	MAHO_TEST_CHECK_MSG(Context, Nearly(DarkTarget, 0.18f / 0.02f, 0.45f),
		std::format("the first frame must snap to 0.18/0.02 = 9, got {:.4f}", DarkTarget));

	Desc.bResetExposure = true;
	MAHO_TEST_REQUIRE_MSG(Context,
		Fixture.RunFrame(Desc, Bright, Depths, Velocities, nullptr, nullptr),
		"the bright snap frame failed");
	const float BrightTarget = Fixture.Exposure.Exposure;
	MAHO_TEST_CHECK_MSG(Context, Nearly(BrightTarget, 0.18f / 20.0f, 0.0005f),
		std::format("the bright scene must target 0.18/20 = 0.009, got {:.5f}", BrightTarget));

	// ── Dark -> bright: one frame must follow the UE SPEED-DOWN linear segment exactly. ────────────
	Desc.bResetExposure = true;
	MAHO_TEST_REQUIRE_MSG(Context,
		Fixture.RunFrame(Desc, Dark, Depths, Velocities, nullptr, nullptr),
		"the dark re-snap frame failed");
	MAHO_TEST_CHECK_MSG(Context, Nearly(Fixture.Exposure.Exposure, DarkTarget, 0.05f),
		"the dark target must be deterministic");
	const float DarkReset = Fixture.Exposure.Exposure;
	Desc.bResetExposure = false;
	MAHO_TEST_REQUIRE_MSG(Context,
		Fixture.RunFrame(Desc, Bright, Depths, Velocities, nullptr, nullptr),
		"the speed-down adaptation frame failed");
	const float DownAfterOne = Fixture.Exposure.Exposure;
	const float DownExpected = UeComputeEyeAdaptation(DarkReset, BrightTarget,
		Desc.DeltaTimeSeconds, Params, false);
	MAHO_TEST_CHECK_MSG(Context, Nearly(DownAfterOne, DownExpected, DownExpected * 3.0e-3f),
		std::format("GPU speed-down {} != CPU mirror {}", DownAfterOne, DownExpected));

	// ── Bright -> dark: the up speed is 2x the down speed, so the log step is twice as large. ──────
	Desc.bResetExposure = true;
	MAHO_TEST_REQUIRE_MSG(Context,
		Fixture.RunFrame(Desc, Bright, Depths, Velocities, nullptr, nullptr),
		"the bright re-snap frame failed");
	const float BrightReset = Fixture.Exposure.Exposure;
	Desc.bResetExposure = false;
	MAHO_TEST_REQUIRE_MSG(Context,
		Fixture.RunFrame(Desc, Dark, Depths, Velocities, nullptr, nullptr),
		"the speed-up adaptation frame failed");
	const float UpAfterOne = Fixture.Exposure.Exposure;
	const float UpExpected = UeComputeEyeAdaptation(BrightReset, DarkTarget,
		Desc.DeltaTimeSeconds, Params, false);
	MAHO_TEST_CHECK_MSG(Context, Nearly(UpAfterOne, UpExpected, UpExpected * 3.0e-3f),
		std::format("GPU speed-up {} != CPU mirror {}", UpAfterOne, UpExpected));
	const float DownLogStep = std::fabs(std::log2(DownAfterOne / DarkReset));
	const float UpLogStep = std::fabs(std::log2(UpAfterOne / BrightReset));
	MAHO_TEST_CHECK_MSG(Context, DownLogStep > 0.0f && UpLogStep > DownLogStep * 1.7f
			&& UpLogStep < DownLogStep * 2.3f,
		std::format("the up/down asymmetry must follow 3.0/1.5 (down step {:.5f}, up step {:.5f})",
			DownLogStep, UpLogStep));

	// ── Many-frame convergence: from bright to dark the eye must climb monotonically and converge. ──
	Desc.bResetExposure = true;
	MAHO_TEST_REQUIRE_MSG(Context,
		Fixture.RunFrame(Desc, Bright, Depths, Velocities, nullptr, nullptr),
		"the convergence start frame failed");
	Desc.bResetExposure = false;
	Desc.DeltaTimeSeconds = 1.0f / 20.0f;
	float Previous = Fixture.Exposure.Exposure;
	bool bMonotone = true;
	bool bOvershoot = false;
	for (int Frame = 0; Frame < 100; ++Frame)
	{
		MAHO_TEST_REQUIRE_MSG(Context,
			Fixture.RunFrame(Desc, Dark, Depths, Velocities, nullptr, nullptr),
			"the convergence frame failed");
		const float Current = Fixture.Exposure.Exposure;
		bMonotone = bMonotone && Current >= Previous - 1.0e-4f;
		bOvershoot = bOvershoot || Current > DarkTarget * 1.01f;
		Previous = Current;
	}
	MAHO_TEST_CHECK(Context, bMonotone);
	MAHO_TEST_CHECK(Context, !bOvershoot);
	MAHO_TEST_CHECK_MSG(Context, std::fabs(std::log2(Previous / DarkTarget)) < 0.05f,
		std::format("100 frames at 20 Hz must converge to the dark target ({:.4f} vs {:.4f})",
			Previous, DarkTarget));

	// ── EV100 window clamp: minEV100 = 0 caps the exposure at 2^0 = 1. ─────────────────────────────
	{
		FPostProcessParams Clamped = Params;
		Clamped.MinEV100 = 0.0f;
		Clamped.MaxEV100 = 12.0f;
		Fixture.Post->SetParams(Clamped);
		Desc.DeltaTimeSeconds = 1.0f / 60.0f;
		Desc.bResetExposure = true;
		MAHO_TEST_REQUIRE_MSG(Context,
			Fixture.RunFrame(Desc, Dark, Depths, Velocities, nullptr, nullptr),
			"the EV-window frame failed");
		MAHO_TEST_CHECK_MSG(Context, Nearly(Fixture.Exposure.Exposure, 1.0f, 0.06f),
			std::format("minEV100=0 must clamp the dark target to 1.0, got {:.4f}",
				Fixture.Exposure.Exposure));
	}

	Fixture.Stop(Context);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) ACES filmic 32^3 LUT: bake / sample chain, CPU mirror, monotone S-curve, rolloff, no double sRGB
// ══════════════════════════════════════════════════════════════════════════════════════════════════

using FMat3Array = std::array<std::array<float, 3>, 3>;

[[nodiscard]] FMat3Array ToMat3(const float (&Matrix)[3][3]) noexcept
{
	return FMat3Array{ std::array<float, 3>{ Matrix[0][0], Matrix[0][1], Matrix[0][2] },
		std::array<float, 3>{ Matrix[1][0], Matrix[1][1], Matrix[1][2] },
		std::array<float, 3>{ Matrix[2][0], Matrix[2][1], Matrix[2][2] } };
}

[[nodiscard]] FMat3Array MultiplyMat3(const FMat3Array& A, const FMat3Array& B) noexcept
{
	FMat3Array Out{};
	for (std::size_t Row = 0; Row < 3; ++Row)
	{
		for (std::size_t Column = 0; Column < 3; ++Column)
		{
			Out[Row][Column] = A[Row][0] * B[0][Column] + A[Row][1] * B[1][Column]
				+ A[Row][2] * B[2][Column];
		}
	}
	return Out;
}

[[nodiscard]] FVec3 MultiplyMat3(const FMat3Array& M, const FVec3& V) noexcept
{
	return FVec3{ M[0][0] * V.X + M[0][1] * V.Y + M[0][2] * V.Z,
		M[1][0] * V.X + M[1][1] * V.Y + M[1][2] * V.Z,
		M[2][0] * V.X + M[2][1] * V.Y + M[2][2] * V.Z };
}

[[nodiscard]] FVec3 MixVec3(const FVec3& A, const FVec3& B, float T) noexcept
{
	return FVec3{ A.X + (B.X - A.X) * T, A.Y + (B.Y - A.Y) * T, A.Z + (B.Z - A.Z) * T };
}

[[nodiscard]] FVec3 CpuExpandGamut(const FVec3& ColorAP1, float ExpandGamut) noexcept
{
	// The shader's `Wide2Xyz` mat3(...) literal is COLUMN-major; these are its rows.
	static constexpr float kWide2Xyz[3][3] = {
		{ 0.5441691f, 0.2395926f, 0.1666943f },
		{ 0.2394656f, 0.7021530f, 0.0583814f },
		{ -0.0023439f, 0.0361834f, 1.0552183f } };
	static const FMat3Array ExpandMat = MultiplyMat3(
		MultiplyMat3(ToMat3(KPostProcessXyzToAp1), ToMat3(kWide2Xyz)),
		ToMat3(KPostProcessAp1ToSrgb));
	const float Luma = ColorAP1.X * KPostProcessAp1Luma[0] + ColorAP1.Y * KPostProcessAp1Luma[1]
		+ ColorAP1.Z * KPostProcessAp1Luma[2];
	const FVec3 Chroma = FVec3{ ColorAP1.X / (std::max)(Luma, 1.0e-8f),
		ColorAP1.Y / (std::max)(Luma, 1.0e-8f), ColorAP1.Z / (std::max)(Luma, 1.0e-8f) };
	const float Dx = Chroma.X - 1.0f;
	const float Dy = Chroma.Y - 1.0f;
	const float Dz = Chroma.Z - 1.0f;
	const float ChromaDistSqr = (Dx * Dx) + (Dy * Dy) + (Dz * Dz);
	const float ExpandAmount = (1.0f - std::exp2(-4.0f * ChromaDistSqr))
		* (1.0f - std::exp2(-4.0f * ExpandGamut * Luma * Luma));
	return MixVec3(ColorAP1, MultiplyMat3(ExpandMat, ColorAP1), ExpandAmount);
}

[[nodiscard]] FVec3 CpuColorCorrect(const FVec3& In, const FPostProcessColorGradingParams& G) noexcept
{
	const float Luma = In.X * KPostProcessAp1Luma[0] + In.Y * KPostProcessAp1Luma[1]
		+ In.Z * KPostProcessAp1Luma[2];
	FVec3 Working{ Luma + (In.X - Luma) * (G.Saturation.X * G.Saturation.W),
		Luma + (In.Y - Luma) * (G.Saturation.Y * G.Saturation.W),
		Luma + (In.Z - Luma) * (G.Saturation.Z * G.Saturation.W) };
	const float Contrast[3] = { G.Contrast.X * G.Contrast.W, G.Contrast.Y * G.Contrast.W,
		G.Contrast.Z * G.Contrast.W };
	const float Gamma[3] = { G.Gamma.X * G.Gamma.W, G.Gamma.Y * G.Gamma.W, G.Gamma.Z * G.Gamma.W };
	const float Gain[3] = { G.Gain.X * G.Gain.W, G.Gain.Y * G.Gain.W, G.Gain.Z * G.Gain.W };
	const float Offset[3] = { G.Offset.X + G.Offset.W, G.Offset.Y + G.Offset.W,
		G.Offset.Z + G.Offset.W };
	const float Channels[3] = { Working.X, Working.Y, Working.Z };
	float Result[3] = {};
	for (int Channel = 0; Channel < 3; ++Channel)
	{
		float Value = (std::max)(Channels[Channel] / 0.18f, 1.0e-8f);
		Value = std::pow(Value, Contrast[Channel]) * 0.18f;
		Value = std::pow((std::max)(Value, 1.0e-8f), 1.0f / (std::max)(Gamma[Channel], 1.0e-4f));
		Result[Channel] = Value * Gain[Channel] + Offset[Channel];
	}
	return FVec3{ Result[0], Result[1], Result[2] };
}

[[nodiscard]] FMat3Array CpuBlueCorrectMatrix(bool bInverse) noexcept
{
	// The shader declares these as GLSL `mat3(...)` literals, which are COLUMN-major: the rows of the
	// matrix are therefore the transpose of the literal order. Written row-major here so the CPU
	// mirror matches `BlueCorrectAP1 = AP0_2_AP1 * BlueCorrect * AP1_2_AP0`.
	static constexpr float kForward[3][3] = {
		{ 0.9404372683f, -0.0183068787f, 0.0778696104f },
		{ 0.0083786969f, 0.8286599939f, 0.1629613092f },
		{ 0.0005471261f, -0.0008833746f, 1.0003362486f } };
	static constexpr float kInverse[3][3] = {
		{ 1.06318f, 0.0233956f, -0.0865726f },
		{ -0.0106337f, 1.20632f, -0.19569f },
		{ -0.000590887f, 0.00105248f, 0.999538f } };
	return MultiplyMat3(MultiplyMat3(ToMat3(KPostProcessAp0ToAp1), ToMat3(bInverse ? kInverse : kForward)),
		ToMat3(KPostProcessAp1ToAp0));
}

[[nodiscard]] FVec3 CpuBlueCorrect(const FVec3& ColorAP1, float Amount) noexcept
{
	static const FMat3Array Forward = CpuBlueCorrectMatrix(false);
	return MixVec3(ColorAP1, MultiplyMat3(Forward, ColorAP1), (std::max)(0.0f, (std::min)(Amount, 1.0f)));
}

[[nodiscard]] FVec3 CpuBlueCorrectInv(const FVec3& ColorAP1, float Amount) noexcept
{
	static const FMat3Array Inverse = CpuBlueCorrectMatrix(true);
	return MixVec3(ColorAP1, MultiplyMat3(Inverse, ColorAP1), (std::max)(0.0f, (std::min)(Amount, 1.0f)));
}

/// @brief The CPU mirror of one LUT texel (the exact `KCombineLutBody` chain).
[[nodiscard]] FVec3 CpuCombineLutColor(const FVec3& LinearColor, const FPostProcessParams& Params)
{
	// 6500K / tint 0 is the identity white balance (the shader's own epsilon branch).
	FVec3 ColorAP1 = Multiply3x3(KPostProcessSrgbToAp1, LinearColor);
	ColorAP1 = CpuExpandGamut(ColorAP1, Params.ExpandGamut);
	ColorAP1 = CpuColorCorrect(ColorAP1, Params.ColorGrading);
	ColorAP1 = CpuBlueCorrect(ColorAP1, Params.BlueCorrection);
	const FVec3 ToneMapped = FilmToneMapAP1(ColorAP1, Params);
	const float ToneCurve = (std::max)(0.0f, (std::min)(Params.ToneCurveAmount, 1.0f));
	ColorAP1 = MixVec3(ColorAP1, ToneMapped, ToneCurve);
	ColorAP1 = CpuBlueCorrectInv(ColorAP1, Params.BlueCorrection);
	FVec3 FilmColor = Multiply3x3(KPostProcessAp1ToSrgb, ColorAP1);
	FilmColor = FVec3{ (std::max)(FilmColor.X, 0.0f), (std::max)(FilmColor.Y, 0.0f),
		(std::max)(FilmColor.Z, 0.0f) };
	return FVec3{ LinearToSrgb(FilmColor.X), LinearToSrgb(FilmColor.Y), LinearToSrgb(FilmColor.Z) };
}

[[nodiscard]] std::vector<FVec3> CpuBakeLut(const FPostProcessParams& Params)
{
	constexpr std::uint32_t Size = 32u;
	std::vector<FVec3> Lut(static_cast<std::size_t>(Size) * Size * Size);
	const FVec3 Zero{ 0.0f, 0.0f, 0.0f };
	const FVec3 LogZero = LogToLin(Zero);
	for (std::uint32_t Z = 0; Z < Size; ++Z)
	{
		for (std::uint32_t Y = 0; Y < Size; ++Y)
		{
			for (std::uint32_t X = 0; X < Size; ++X)
			{
				const FVec3 Neutral{ static_cast<float>(X) / (Size - 1u),
					static_cast<float>(Y) / (Size - 1u), static_cast<float>(Z) / (Size - 1u) };
				const FVec3 LogColor = LogToLin(Neutral);
				const FVec3 Linear{ LogColor.X - LogZero.X, LogColor.Y - LogZero.Y,
					LogColor.Z - LogZero.Z };
				Lut[((static_cast<std::size_t>(Z) * Size) + Y) * Size + X] = CpuCombineLutColor(Linear,
					Params);
			}
		}
	}
	return Lut;
}

[[nodiscard]] FVec3 CpuSampleLut(const std::vector<FVec3>& Lut, const FVec3& LinearColor)
{
	constexpr std::uint32_t Size = 32u;
	const FVec3 LogZero = LogToLin(FVec3{ 0.0f, 0.0f, 0.0f });
	const FVec3 Clamped{ (std::max)(LinearColor.X, 0.0f), (std::max)(LinearColor.Y, 0.0f),
		(std::max)(LinearColor.Z, 0.0f) };
	const FVec3 Encoded = LinToLog(FVec3{ Clamped.X + LogZero.X, Clamped.Y + LogZero.Y,
		Clamped.Z + LogZero.Z });
	const FVec3 Uvw{ Encoded.X * (31.0f / 32.0f) + (0.5f / 32.0f),
		Encoded.Y * (31.0f / 32.0f) + (0.5f / 32.0f),
		Encoded.Z * (31.0f / 32.0f) + (0.5f / 32.0f) };
	const auto Axis = [](float UvwValue, std::uint32_t& OutLower, std::uint32_t& OutUpper,
		float& OutFraction)
	{
		float Position = UvwValue * static_cast<float>(Size) - 0.5f;
		Position = (std::max)(0.0f, (std::min)(Position, static_cast<float>(Size - 1u)));
		OutLower = static_cast<std::uint32_t>(Position);
		OutUpper = (std::min)(OutLower + 1u, Size - 1u);
		OutFraction = Position - static_cast<float>(OutLower);
	};
	std::uint32_t X0{}, X1{}, Y0{}, Y1{}, Z0{}, Z1{};
	float TX{}, TY{}, TZ{};
	Axis(Uvw.X, X0, X1, TX);
	Axis(Uvw.Y, Y0, Y1, TY);
	Axis(Uvw.Z, Z0, Z1, TZ);
	const auto At = [&Lut](std::uint32_t X, std::uint32_t Y, std::uint32_t Z)
	{
		return Lut[((static_cast<std::size_t>(Z) * Size) + Y) * Size + X];
	};
	const FVec3 C000 = At(X0, Y0, Z0);
	const FVec3 C100 = At(X1, Y0, Z0);
	const FVec3 C010 = At(X0, Y1, Z0);
	const FVec3 C110 = At(X1, Y1, Z0);
	const FVec3 C001 = At(X0, Y0, Z1);
	const FVec3 C101 = At(X1, Y0, Z1);
	const FVec3 C011 = At(X0, Y1, Z1);
	const FVec3 C111 = At(X1, Y1, Z1);
	const FVec3 C00 = MixVec3(C000, C100, TX);
	const FVec3 C10 = MixVec3(C010, C110, TX);
	const FVec3 C01 = MixVec3(C001, C101, TX);
	const FVec3 C11 = MixVec3(C011, C111, TX);
	const FVec3 C0 = MixVec3(C00, C10, TY);
	const FVec3 C1 = MixVec3(C01, C11, TY);
	return MixVec3(C0, C1, TZ);
}

void AcesFilmicLutCurveAndRolloff(::Maho::Test::FCaseContext& Context)
{
	FPostProcessParams Params = MakeNonTemporalParams();
	Params.bUseAcesColorGradingLut = true;
	Params.ToneMapper = EToneMapperType::ACESFitted;
	Params.bEnableFilmCurve = true;
	Params.FilmSlope = 0.88f;
	Params.FilmToe = 0.55f;
	Params.FilmShoulder = 0.26f;
	Params.FilmBlackClip = 0.0f;
	Params.FilmWhiteClip = 0.04f;
	Params.BlueCorrection = 0.6f;
	Params.ExpandGamut = 1.0f;
	Params.ToneCurveAmount = 1.0f;
	Params.DitherStrength = 0.0f;
	Params.WhiteBalanceKelvin = 6500.0f;
	Params.WhiteBalanceTint = 0.0f;

	constexpr std::uint32_t Width = 64u;
	constexpr std::uint32_t Height = 8u;
	const std::size_t PixelCount = static_cast<std::size_t>(Width) * Height;
	FGpuFixture Fixture;
	MAHO_TEST_REQUIRE_MSG(Context, Fixture.Start(Context, Width, Height, Params, false), Fixture.Error);

	const std::vector<FVec3> Lut = CpuBakeLut(Params);
	const std::vector<float> Depths(PixelCount, 0.5f);
	const std::vector<FVec2> Velocities(PixelCount, FVec2{ 0.0f, 0.0f });

	// ── (a) A log-spaced ramp over [0.002, 100] must be monotone in the 8-bit output. ──────────────
	std::vector<FVec3> Ramp(PixelCount);
	for (std::uint32_t Y = 0; Y < Height; ++Y)
	{
		for (std::uint32_t X = 0; X < Width; ++X)
		{
			const float T = static_cast<float>(X) / static_cast<float>(Width - 1u);
			const float Value = std::exp2(std::log2(0.002f) + (std::log2(100.0f) - std::log2(0.002f)) * T);
			Ramp[(static_cast<std::size_t>(Y) * Width) + X] = FVec3{ Value, Value, Value };
		}
	}
	std::vector<std::uint8_t> RampLdr;
	{
		FPostProcessFrameDesc Desc{};
		Desc.DeltaTimeSeconds = 1.0f / 60.0f;
		MAHO_TEST_REQUIRE_MSG(Context,
			Fixture.RunFrame(Desc, Ramp, Depths, Velocities, nullptr, &RampLdr),
			"the ACES LUT ramp frame failed");
	}
	bool bMonotone = true;
	for (std::uint32_t Y = 0; Y < Height; ++Y)
	{
		for (std::uint32_t X = 1u; X < Width; ++X)
		{
			const float Previous = LdrLuma(RampLdr, Width, X - 1u, Y);
			const float Current = LdrLuma(RampLdr, Width, X, Y);
			bMonotone = bMonotone && Current >= Previous - (1.0f / 255.0f);
		}
	}
	MAHO_TEST_CHECK_MSG(Context, bMonotone, "the ACES LUT ramp must be monotone");
	// The CPU FilmToneMap + single LinearToSrgb reference must agree with the baked/sampled LUT.
	for (std::uint32_t Y = 0; Y < Height; ++Y)
	{
		for (std::uint32_t X = 0; X < Width; ++X)
		{
			const FVec3 Expected = CpuSampleLut(Lut, Ramp[(static_cast<std::size_t>(Y) * Width) + X]);
			const FVec3 Actual = LdrPixel(RampLdr, Width, X, Y);
			MAHO_TEST_CHECK_MSG(Context, Nearly(Actual.X, Expected.X, 0.04f)
					&& Nearly(Actual.Y, Expected.Y, 0.04f) && Nearly(Actual.Z, Expected.Z, 0.04f),
				std::format("LUT sample mismatch at ({},{}): gpu ({:.3f},{:.3f},{:.3f}) cpu "
					"({:.3f},{:.3f},{:.3f})", X, Y, Actual.X, Actual.Y, Actual.Z, Expected.X, Expected.Y,
					Expected.Z));
		}
	}

	// ── (b) Specific colours: 0.18 grey anchor, 1/10/100 rolloff, saturated red / blue. ────────────
	struct FProbe
	{
		FVec3 Color;
		const char* Name;
	};
	const FProbe Probes[] = {
		{ FVec3{ 0.18f, 0.18f, 0.18f }, "0.18 grey" },
		{ FVec3{ 1.0f, 1.0f, 1.0f }, "1.0 white" },
		{ FVec3{ 10.0f, 10.0f, 10.0f }, "10.0 white" },
		{ FVec3{ 100.0f, 100.0f, 100.0f }, "100.0 white" },
		{ FVec3{ 1.0f, 0.05f, 0.05f }, "saturated red" },
		{ FVec3{ 0.05f, 0.05f, 1.0f }, "saturated blue" },
	};
	std::vector<FVec3> ProbePixels(PixelCount, FVec3{ 0.0f, 0.0f, 0.0f });
	for (std::size_t Index = 0; Index < std::size(Probes); ++Index)
	{
		ProbePixels[Index] = Probes[Index].Color;
	}
	std::vector<std::uint8_t> ProbeLdr;
	{
		FPostProcessFrameDesc Desc{};
		Desc.DeltaTimeSeconds = 1.0f / 60.0f;
		MAHO_TEST_REQUIRE_MSG(Context,
			Fixture.RunFrame(Desc, ProbePixels, Depths, Velocities, nullptr, &ProbeLdr),
			"the ACES LUT probe frame failed");
	}
	for (std::size_t Index = 0; Index < std::size(Probes); ++Index)
	{
		const FVec3 Actual = LdrPixel(ProbeLdr, Width, static_cast<std::uint32_t>(Index), 0u);
		const FVec3 Expected = CpuSampleLut(Lut, Probes[Index].Color);
		MAHO_TEST_CHECK_MSG(Context, Nearly(Actual.X, Expected.X, 0.04f)
				&& Nearly(Actual.Y, Expected.Y, 0.04f) && Nearly(Actual.Z, Expected.Z, 0.04f),
			std::format("{} LUT mismatch: gpu ({:.3f},{:.3f},{:.3f}) cpu ({:.3f},{:.3f},{:.3f})",
				Probes[Index].Name, Actual.X, Actual.Y, Actual.Z, Expected.X, Expected.Y, Expected.Z));
	}
	// Middle-grey anchor: the display value must be a mid grey, not a double-encoded highlight.
	const FVec3 Grey = LdrPixel(ProbeLdr, Width, 0u, 0u);
	const float GreyLuma = 0.2126f * Grey.X + 0.7152f * Grey.Y + 0.0722f * Grey.Z;
	MAHO_TEST_CHECK_MSG(Context, GreyLuma > 0.2f && GreyLuma < 0.75f,
		std::format("0.18 grey must land in the mid tones, got luma {:.3f}", GreyLuma));
	// High-light rolloff: 1.0 < 10.0 <= 100.0 (a hard clamp would make them identical).
	const float White1 = LdrLuma(ProbeLdr, Width, 1u, 0u);
	const float White10 = LdrLuma(ProbeLdr, Width, 2u, 0u);
	const float White100 = LdrLuma(ProbeLdr, Width, 3u, 0u);
	MAHO_TEST_CHECK_MSG(Context, White1 < White10 && White10 <= White100 + (1.0f / 255.0f),
		std::format("the filmic rolloff must stay ordered (1:{:.3f}, 10:{:.3f}, 100:{:.3f})", White1,
			White10, White100));
	MAHO_TEST_CHECK_MSG(Context, White100 <= 1.0f + 1.0e-4f && White1 < 0.999f,
		"the tone curve must roll off rather than hard-clip at 1.0");
	// Saturated red stays red, saturated blue stays blue (no hue flip through the AP0 modifiers).
	const FVec3 Red = LdrPixel(ProbeLdr, Width, 4u, 0u);
	const FVec3 Blue = LdrPixel(ProbeLdr, Width, 5u, 0u);
	MAHO_TEST_CHECK_MSG(Context, Red.X > Red.Y && Red.X > Red.Z,
		std::format("saturated red lost its hue ({:.3f},{:.3f},{:.3f})", Red.X, Red.Y, Red.Z));
	MAHO_TEST_CHECK_MSG(Context, Blue.Z > Blue.X && Blue.Z > Blue.Y,
		std::format("saturated blue lost its hue ({:.3f},{:.3f},{:.3f})", Blue.X, Blue.Y, Blue.Z));

	Fixture.Stop(Context);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) True low-resolution TSR: 67% -> 100%, odd extents, 19-phase jitter, disocclusion
// ══════════════════════════════════════════════════════════════════════════════════════════════════

[[nodiscard]] FPostProcessParams MakeTsrParams(float RenderScale)
{
	FPostProcessParams Params = MakeNonTemporalParams();
	Params.AntiAliasingType = EAntiAliasingType::Tsr;
	Params.Tsr.bEnabled = true;
	Params.Tsr.RenderScale = RenderScale;
	Params.Tsr.UpsampleSharpness = 0.75f;
	Params.Tsr.bEnableShadingRejection = false;
	Params.Tsr.bSmoothReprojectionField = true;
	Params.Tsr.ReprojectionSmoothingStrength = 0.5f;
	Params.Taa.bEnabled = true;
	Params.Taa.HistoryWeightMin = 0.04f;
	Params.Taa.HistoryWeightMax = 0.95f;
	Params.Taa.VarianceGamma = 1.25f;
	Params.Taa.VelocityRejectionScale = 1.0f;
	Params.Taa.DisocclusionDepthThreshold = 0.02f;
	Params.Taa.bResetHistory = false;
	return Params;
}

[[nodiscard]] FMat4 MakeProjection(float Aspect)
{
	return FMat4::Perspective(KPi * 0.5f, Aspect, 0.1f, 100.0f);
}

void TsrLowResUpscale67To100(::Maho::Test::FCaseContext& Context)
{
	// ── The pure-math contracts: prime jitter periods and ceil internal extents. ───────────────────
	MAHO_TEST_CHECK(Context, PostProcessTsrJitterPhases(1.0f) == 11u);
	MAHO_TEST_CHECK(Context, PostProcessTsrJitterPhases(0.75f) == 17u);
	MAHO_TEST_CHECK(Context, PostProcessTsrJitterPhases(0.67f) == 19u);
	MAHO_TEST_CHECK(Context, PostProcessTsrJitterPhases(0.5f) == 37u);
	{
		const FPostProcessExtent E192 = PostProcessTsrInternalExtent(192u, 108u, 0.67f);
		MAHO_TEST_CHECK(Context, E192.Width == 129u && E192.Height == 73u);
		const FPostProcessExtent E321 = PostProcessTsrInternalExtent(321u, 181u, 0.67f);
		MAHO_TEST_CHECK(Context, E321.Width == 216u && E321.Height == 122u);
		const FPostProcessExtent E641 = PostProcessTsrInternalExtent(641u, 361u, 0.67f);
		MAHO_TEST_CHECK(Context, E641.Width == 430u && E641.Height == 242u);
		const FPostProcessExtent E100 = PostProcessTsrInternalExtent(192u, 108u, 1.0f);
		MAHO_TEST_CHECK(Context, E100.Width == 192u && E100.Height == 108u);
		const FPostProcessExtent E50 = PostProcessTsrInternalExtent(192u, 108u, 0.5f);
		MAHO_TEST_CHECK(Context, E50.Width == 96u && E50.Height == 54u);
	}
	{
		// 19 jitter phases must all be distinct and inside [-0.5, 0.5).
		std::array<FVec2, 19> Seen{};
		for (std::uint32_t Frame = 0; Frame < 19u; ++Frame)
		{
			const FVec2 Jitter = PostProcessHaltonJitter(Frame, 19u, 129u, 73u);
			MAHO_TEST_CHECK(Context, Jitter.X >= -0.5f && Jitter.X < 0.5f && Jitter.Y >= -0.5f
				&& Jitter.Y < 0.5f);
			for (std::uint32_t Prior = 0; Prior < Frame; ++Prior)
			{
				MAHO_TEST_CHECK(Context, !(Nearly(Jitter.X, Seen[Prior].X, 0.0f)
					&& Nearly(Jitter.Y, Seen[Prior].Y, 0.0f)));
			}
			Seen[Frame] = Jitter;
		}
	}

	constexpr std::uint32_t OutW = 192u;
	constexpr std::uint32_t OutH = 108u;
	constexpr float Scale = 0.67f;
	FPostProcessParams Params = MakeTsrParams(Scale);
	FGpuFixture Fixture;
	MAHO_TEST_REQUIRE_MSG(Context, Fixture.Start(Context, OutW, OutH, Params, true), Fixture.Error);
	const std::uint32_t InW = Fixture.InWidth;
	const std::uint32_t InH = Fixture.InHeight;
	MAHO_TEST_CHECK(Context, InW == 129u && InH == 73u);
	const std::size_t InCount = static_cast<std::size_t>(InW) * InH;
	const std::size_t OutCount = static_cast<std::size_t>(OutW) * OutH;
	const FMat4 Projection = MakeProjection(static_cast<float>(OutW) / static_cast<float>(OutH));
	const FMat4 CurrInvViewProj = PostProcessInvertMatrix(Projection);
	const FMat4 PrevViewProj = Projection;

	// ── (a) A static sub-pixel vertical edge: the 19-phase low-res input reconstructs to 100%. ─────
	// The ground truth is a hard vertical edge at output coordinate 96.25; pixel 96 is 75% white.
	constexpr float EdgeX = 96.25f;
	std::vector<float> Depths(InCount, 0.9f);
	std::vector<FVec2> Velocities(InCount, FVec2{ 0.0f, 0.0f });
	std::vector<FVec3> LowRes(InCount);
	const auto FillEdge = [&](std::uint32_t Frame)
	{
		const FVec2 Jitter = PostProcessHaltonJitter(Frame, 19u, InW, InH);
		for (std::uint32_t Y = 0; Y < InH; ++Y)
		{
			for (std::uint32_t X = 0; X < InW; ++X)
			{
				const float SampleX = (static_cast<float>(X) + 0.5f - Jitter.X)
					* static_cast<float>(OutW) / static_cast<float>(InW);
				const float Value = (SampleX >= EdgeX) ? 1.0f : 0.0f;
				LowRes[(static_cast<std::size_t>(Y) * InW) + X] = FVec3{ Value, Value, Value };
			}
		}
		return Jitter;
	};
	// The ideal full-resolution edge coverage (the box-filtered ground truth).
	const auto Ideal = [&](std::uint32_t X)
	{
		if (static_cast<float>(X) >= EdgeX)
		{
			return 1.0f;
		}
		if (static_cast<float>(X + 1u) <= EdgeX)
		{
			return 0.0f;
		}
		return static_cast<float>(X + 1u) - EdgeX;
	};
	std::vector<FVec3> History;
	FVec2 PrevJitter{ 0.0f, 0.0f };
	double FirstFrameMse = 0.0;
	for (std::uint32_t Frame = 0; Frame < 19u; ++Frame)
	{
		const FVec2 Jitter = FillEdge(Frame);
		FPostProcessFrameDesc Desc{};
		Desc.CurrInvViewProj = CurrInvViewProj;
		Desc.PrevViewProj = PrevViewProj;
		Desc.JitterPixels = Jitter;
		Desc.PrevJitterPixels = PrevJitter;
		Desc.bResetTaaHistory = Frame == 0u;
		Desc.HistoryViewId = 0u;
		Desc.DeltaTimeSeconds = 1.0f / 60.0f;
		MAHO_TEST_REQUIRE_MSG(Context,
			Fixture.RunFrame(Desc, LowRes, Depths, Velocities, &History, nullptr),
			"the low-resolution TSR edge frame failed");
		PrevJitter = Jitter;
		if (Frame == 0u)
		{
			double Sum = 0.0;
			for (std::uint32_t Y = 0; Y < OutH; ++Y)
			{
				for (std::uint32_t X = 0; X < OutW; ++X)
				{
					const FVec3 Pixel = History[(static_cast<std::size_t>(Y) * OutW) + X];
					const float Difference = Pixel.X - Ideal(X);
					Sum += static_cast<double>(Difference * Difference);
				}
			}
			FirstFrameMse = Sum / static_cast<double>(OutCount);
		}
	}
	// The ideal coverage vs the final reconstructed image (row-averaged MSE over the edge rows).
	double FinalMse = 0.0;
	for (std::uint32_t Y = 0; Y < OutH; ++Y)
	{
		for (std::uint32_t X = 0; X < OutW; ++X)
		{
			const FVec3 Pixel = History[(static_cast<std::size_t>(Y) * OutW) + X];
			const float Difference = Pixel.X - Ideal(X);
			MAHO_TEST_CHECK(Context, IsFinite(Pixel));
			FinalMse += static_cast<double>(Difference * Difference);
		}
	}
	FinalMse /= static_cast<double>(OutCount);

	MAHO_TEST_CHECK_MSG(Context, FinalMse < FirstFrameMse,
		std::format("multi-frame TSR must improve on the single-frame reconstruction (final {:.6f}, "
			"first {:.6f})", FinalMse, FirstFrameMse));
	// Flat background: a region far from the edge stays exactly the flat colour (no half-pixel drift).
	for (std::uint32_t Y = 0; Y < OutH; ++Y)
	{
		for (std::uint32_t X = 0; X < 20u; ++X)
		{
			const FVec3 Pixel = History[(static_cast<std::size_t>(Y) * OutW) + X];
			MAHO_TEST_CHECK_MSG(Context, Nearly(Pixel.X, 0.0f, 1.0e-3f) && Nearly(Pixel.Y, 0.0f, 1.0e-3f)
					&& Nearly(Pixel.Z, 0.0f, 1.0e-3f),
				"a flat background must not drift");
		}
	}
	// ── (a2) A high-frequency band-limited pattern: multi-frame TSR must beat a single-frame
	// bilinear upsample by a clear MSE margin. ─────────────────────────────────────────────────────
	{
		// Low amplitude so the HDR-weight kernel is in its linear regime: this isolates the spatial
		// reconstruction response from the nonlinear HDR anti-ringing weights. The 2D pattern varies
		// along BOTH axes so the 5-tap kernel is exercised in its real 2D form.
		constexpr float Period = 8.0f;
		const auto Signal = [Period](float X, float Y)
		{
			return 0.5f + 0.02f * std::sin((2.0f * KPi * X) / Period)
				* std::sin((2.0f * KPi * Y) / Period);
		};
		std::vector<FVec3> Frame0;
		FVec2 SinePrevJitter{ 0.0f, 0.0f };
		double SingleFrameMse = 0.0f;
		constexpr std::uint32_t Margin = 8u;
		const double InteriorCount = static_cast<double>(OutW - (2u * Margin))
			* static_cast<double>(OutH - (2u * Margin));
		for (std::uint32_t Frame = 0; Frame < 19u; ++Frame)
		{
			const FVec2 Jitter = PostProcessHaltonJitter(Frame, 19u, InW, InH);
			for (std::uint32_t Y = 0; Y < InH; ++Y)
			{
				const float SampleY = (static_cast<float>(Y) + 0.5f - Jitter.Y)
					* static_cast<float>(OutH) / static_cast<float>(InH);
				for (std::uint32_t X = 0; X < InW; ++X)
				{
					const float SampleX = (static_cast<float>(X) + 0.5f - Jitter.X)
						* static_cast<float>(OutW) / static_cast<float>(InW);
					const float Value = Signal(SampleX, SampleY);
					LowRes[(static_cast<std::size_t>(Y) * InW) + X] = FVec3{ Value, Value, Value };
				}
			}
			if (Frame == 0u)
			{
				Frame0 = LowRes;
			}
			FPostProcessFrameDesc Desc{};
			Desc.CurrInvViewProj = CurrInvViewProj;
			Desc.PrevViewProj = PrevViewProj;
			Desc.JitterPixels = Jitter;
			Desc.PrevJitterPixels = SinePrevJitter;
			Desc.bResetTaaHistory = Frame == 0u;
			Desc.HistoryViewId = 0u;
			Desc.DeltaTimeSeconds = 1.0f / 60.0f;
			MAHO_TEST_REQUIRE_MSG(Context,
				Fixture.RunFrame(Desc, LowRes, Depths, Velocities, &History, nullptr),
				"the high-frequency TSR frame failed");
			SinePrevJitter = Jitter;
			if (Frame == 0u)
			{
				double Sum = 0.0;
				for (std::uint32_t Y = Margin; Y < OutH - Margin; ++Y)
				{
					for (std::uint32_t X = Margin; X < OutW - Margin; ++X)
					{
						const float Expected = Signal(static_cast<float>(X) + 0.5f,
							static_cast<float>(Y) + 0.5f);
						const float Value = History[(static_cast<std::size_t>(Y) * OutW) + X].X;
						const float Difference = Value - Expected;
						Sum += static_cast<double>(Difference * Difference);
					}
				}
				SingleFrameMse = Sum / InteriorCount;
			}
		}
		double TsrMse = 0.0;
		for (std::uint32_t Y = Margin; Y < OutH - Margin; ++Y)
		{
			for (std::uint32_t X = Margin; X < OutW - Margin; ++X)
			{
				const float Expected = Signal(static_cast<float>(X) + 0.5f,
					static_cast<float>(Y) + 0.5f);
				const FVec3 Pixel = History[(static_cast<std::size_t>(Y) * OutW) + X];
				const float Difference = Pixel.X - Expected;
				MAHO_TEST_CHECK(Context, IsFinite(Pixel));
				TsrMse += static_cast<double>(Difference * Difference);
			}
		}
		TsrMse /= InteriorCount;

		double BilinearMse = 0.0;
		for (std::uint32_t Y = Margin; Y < OutH - Margin; ++Y)
		{
			const float UvY = (static_cast<float>(Y) + 0.5f) / static_cast<float>(OutH);
			const float SampleY = UvY * static_cast<float>(InH);
			const float Texel1Y = std::floor(SampleY - 0.5f) + 0.5f;
			const float FracY = SampleY - Texel1Y;
			const std::uint32_t Y0 = static_cast<std::uint32_t>(
				(std::max)(0.0f, (std::min)(std::floor(SampleY - 0.5f), static_cast<float>(InH - 1u))));
			const std::uint32_t Y1 = (std::min)(Y0 + 1u, InH - 1u);
			for (std::uint32_t X = Margin; X < OutW - Margin; ++X)
			{
				const float UvX = (static_cast<float>(X) + 0.5f) / static_cast<float>(OutW);
				const float SampleX = UvX * static_cast<float>(InW);
				const float Texel1X = std::floor(SampleX - 0.5f) + 0.5f;
				const float FracX = SampleX - Texel1X;
				const std::uint32_t X0 = static_cast<std::uint32_t>(
					(std::max)(0.0f, (std::min)(std::floor(SampleX - 0.5f), static_cast<float>(InW - 1u))));
				const std::uint32_t X1 = (std::min)(X0 + 1u, InW - 1u);
				const auto At = [&Frame0, InW](std::uint32_t PX, std::uint32_t PY)
				{
					return Frame0[(static_cast<std::size_t>(PY) * InW) + PX].X;
				};
				const float Top = At(X0, Y0) + (At(X1, Y0) - At(X0, Y0)) * FracX;
				const float Bottom = At(X0, Y1) + (At(X1, Y1) - At(X0, Y1)) * FracX;
				const float Value = Top + (Bottom - Top) * FracY;
				const float Expected = Signal(static_cast<float>(X) + 0.5f,
					static_cast<float>(Y) + 0.5f);
				const float Difference = Value - Expected;
				BilinearMse += static_cast<double>(Difference * Difference);
			}
		}
		BilinearMse /= InteriorCount;
		Context.Report(std::format("high-frequency MSE: single-frame TSR {:.8f}, 19-frame TSR {:.8f}, "
			"bilinear {:.8f}", SingleFrameMse, TsrMse, BilinearMse));
		MAHO_TEST_CHECK_MSG(Context, TsrMse * 2.0 < BilinearMse,
			std::format("high-frequency TSR must beat a bilinear upsample by at least 2x (tsr {:.6f}, "
				"bilinear {:.6f})", TsrMse, BilinearMse));
	}
	FPostProcessStats PostStats = Fixture.Post->GetStats();
	MAHO_TEST_CHECK_MSG(Context, PostStats.TsrReconstructionPasses > 0u && PostStats.TsrPasses > 0u,
		"a low-resolution TSR frame must report reconstruction passes");
	MAHO_TEST_CHECK_MSG(Context, Fixture.Post->GetTsrInternalWidth() == 129u
			&& Fixture.Post->GetTsrInternalHeight() == 73u,
		std::format("the derived internal extent must be 129x73, got {}x{}",
			Fixture.Post->GetTsrInternalWidth(), Fixture.Post->GetTsrInternalHeight()));

	// ── (b) Moving foreground + revealed background: no ghosting, no NaN/Inf. ─────────────────────
	// A 6-texel-wide foreground block moves TWO low-res texels per frame over a static background.
	const std::vector<FVec3> Background(InCount, FVec3{ 0.1f, 0.1f, 0.1f });
	const FVec3 Foreground{ 0.9f, 0.1f, 0.1f };
	std::vector<float> MovDepths(InCount, 0.0f);
	std::vector<FVec2> MovVelocities(InCount, FVec2{ 0.0f, 0.0f });
	std::vector<FVec3> MovColors(InCount, FVec3{ 0.1f, 0.1f, 0.1f });
	constexpr std::uint32_t BlockHeight = 20u;
	constexpr std::uint32_t BlockWidth = 6u;
	constexpr std::uint32_t StartX = 4u;
	constexpr std::uint32_t MovePerFrame = 2u;
	constexpr std::uint32_t BlockY = 26u;
	const auto FillMoving = [&](std::uint32_t Frame)
	{
		MovColors.assign(InCount, FVec3{ 0.1f, 0.1f, 0.1f });
		MovDepths.assign(InCount, 0.0f);
		MovVelocities.assign(InCount, FVec2{ 0.0f, 0.0f });
		const std::uint32_t BlockX = StartX + (Frame * MovePerFrame);
		for (std::uint32_t Y = BlockY; Y < BlockY + BlockHeight; ++Y)
		{
			for (std::uint32_t X = BlockX; X < BlockX + BlockWidth; ++X)
			{
				const std::size_t Index = (static_cast<std::size_t>(Y) * InW) + X;
				MovColors[Index] = Foreground;
				MovDepths[Index] = 0.9f;
				MovVelocities[Index] = FVec2{ -static_cast<float>(MovePerFrame) / static_cast<float>(InW),
					0.0f };
			}
		}
	};
	bool bAllFinite = true;
	std::vector<FVec3> MovHistory;
	for (std::uint32_t Frame = 0; Frame < 6u; ++Frame)
	{
		FillMoving(Frame);
		FPostProcessFrameDesc Desc{};
		Desc.CurrInvViewProj = CurrInvViewProj;
		Desc.PrevViewProj = PrevViewProj;
		Desc.JitterPixels = FVec2{ 0.0f, 0.0f };
		Desc.PrevJitterPixels = FVec2{ 0.0f, 0.0f };
		Desc.bResetTaaHistory = Frame == 0u;
		Desc.HistoryViewId = 0u;
		Desc.DeltaTimeSeconds = 1.0f / 60.0f;
		MAHO_TEST_REQUIRE_MSG(Context,
			Fixture.RunFrame(Desc, MovColors, MovDepths, MovVelocities, &MovHistory, nullptr),
			"the moving-foreground TSR frame failed");
		for (const FVec3& Pixel : MovHistory)
		{
			bAllFinite = bAllFinite && IsFinite(Pixel);
		}
	}
	MAHO_TEST_CHECK(Context, bAllFinite);
	const std::uint32_t LastFrame = 5u;
	// Render the SAME final frame with a freshly reset history. The current-frame reconstruction is the
	// reference: a temporal ghost is an EXCESS over that, not the legitimate spatial footprint of the
	// low-resolution reconstruction kernel.
	std::vector<FVec3> FreshHistory;
	{
		FillMoving(LastFrame);
		FPostProcessFrameDesc Desc{};
		Desc.CurrInvViewProj = CurrInvViewProj;
		Desc.PrevViewProj = PrevViewProj;
		Desc.JitterPixels = FVec2{ 0.0f, 0.0f };
		Desc.PrevJitterPixels = FVec2{ 0.0f, 0.0f };
		Desc.bResetTaaHistory = true;
		Desc.HistoryViewId = 0u;
		Desc.DeltaTimeSeconds = 1.0f / 60.0f;
		MAHO_TEST_REQUIRE_MSG(Context,
			Fixture.RunFrame(Desc, MovColors, MovDepths, MovVelocities, &FreshHistory, nullptr),
			"the fresh-history comparison frame failed");
	}
	// The revealed strip is exactly the area covered by the previous frame's foreground and not the
	// current frame's. The accumulated history must not carry a foreground red excess there.
	std::uint32_t RevealedCount = 0;
	std::uint32_t GhostCount = 0;
	for (std::uint32_t Y = 0; Y < OutH; ++Y)
	{
		const std::uint32_t InY = (std::min)(static_cast<std::uint32_t>(
			(static_cast<float>(Y) + 0.5f) * static_cast<float>(InH) / static_cast<float>(OutH)), InH - 1u);
		if (InY < BlockY || InY >= BlockY + BlockHeight)
		{
			continue;
		}
		for (std::uint32_t X = 0; X < OutW; ++X)
		{
			const std::uint32_t InX = (std::min)(static_cast<std::uint32_t>(
				(static_cast<float>(X) + 0.5f) * static_cast<float>(InW) / static_cast<float>(OutW)),
				InW - 1u);
			const std::uint32_t PrevX = StartX + ((LastFrame - 1u) * MovePerFrame);
			const std::uint32_t CurrX = StartX + (LastFrame * MovePerFrame);
			const bool bWasForeground = InX >= PrevX && InX < PrevX + BlockWidth;
			const bool bIsForeground = InX >= CurrX && InX < CurrX + BlockWidth;
			if (!bWasForeground || bIsForeground)
			{
				continue;
			}
			++RevealedCount;
			const FVec3 Pixel = MovHistory[(static_cast<std::size_t>(Y) * OutW) + X];
			const FVec3 Fresh = FreshHistory[(static_cast<std::size_t>(Y) * OutW) + X];
			if (Pixel.X > Fresh.X + 0.05f)
			{
				++GhostCount;
			}
		}
	}
	MAHO_TEST_CHECK_MSG(Context, RevealedCount > 0u, "the moving-foreground test revealed no pixels");
	MAHO_TEST_CHECK_MSG(Context, GhostCount == 0u,
		std::format("{} of {} revealed pixels exceed the current-frame reconstruction (ghost)",
			GhostCount, RevealedCount));
	PostStats = Fixture.Post->GetStats();
	MAHO_TEST_CHECK_MSG(Context, PostStats.TsrReconstructionPasses > 0u,
		"the moving low-resolution TSR path must report reconstruction passes");

	Fixture.Stop(Context);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The AAA quality preset: parse / budget / params plus a real GPU end-to-end chain
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void QualityPresetAaaEndToEnd(::Maho::Test::FCaseContext& Context)
{
	// ── (a) Parsing and the TSR scale resolver. ─────────────────────────────────────────────────────
	{
		EQualityPresetType Parsed = EQualityPresetType::Aaa;
		MAHO_TEST_CHECK(Context, ParseQualityPreset("default", Parsed)
			&& Parsed == EQualityPresetType::Default);
		MAHO_TEST_CHECK(Context, ParseQualityPreset("AAA", Parsed)
			&& Parsed == EQualityPresetType::Aaa);
		MAHO_TEST_CHECK(Context, ParseQualityPreset("Aaa", Parsed)
			&& Parsed == EQualityPresetType::Aaa);
		MAHO_TEST_CHECK(Context, ParseQualityPreset("default", Parsed)
			&& Parsed == EQualityPresetType::Default);
		const EQualityPresetType Unchanged = Parsed;
		MAHO_TEST_CHECK(Context, !ParseQualityPreset("cinematic", Parsed));
		MAHO_TEST_CHECK(Context, Parsed == Unchanged);
		MAHO_TEST_CHECK(Context, !ParseQualityPreset("", Parsed));
	}
	MAHO_TEST_CHECK(Context, ResolveTsrRenderScale(EQualityPresetType::Default, std::nullopt) == 1.0f);
	MAHO_TEST_CHECK(Context, ResolveTsrRenderScale(EQualityPresetType::Aaa, std::nullopt) == 0.67f);
	MAHO_TEST_CHECK(Context, ResolveTsrRenderScale(EQualityPresetType::Aaa, 0.50f) == 0.50f);
	MAHO_TEST_CHECK(Context, ResolveTsrRenderScale(EQualityPresetType::Aaa, 0.67f) == 0.67f);
	MAHO_TEST_CHECK(Context, ResolveTsrRenderScale(EQualityPresetType::Aaa, 0.75f) == 0.75f);
	MAHO_TEST_CHECK(Context, ResolveTsrRenderScale(EQualityPresetType::Aaa, 1.00f) == 1.00f);
	MAHO_TEST_CHECK(Context, ResolveTsrRenderScale(EQualityPresetType::Aaa, 0.3f) == 0.67f);

	// ── (b) Default must be a byte-for-byte no-op on the post-process parameter block. ──────────────
	{
		FPostProcessParams Base;
		FPostProcessParams Copy = Base;
		ApplyQualityPresetToPostProcess(EQualityPresetType::Default, 1.0f, Copy);
		MAHO_TEST_CHECK(Context, std::memcmp(&Base, &Copy, sizeof(FPostProcessParams)) == 0);
	}

	// ── (c) AAA arms every documented post-process control. ────────────────────────────────────────
	FPostProcessParams Aaa;
	Aaa.bEnableBloom = false;
	Aaa.bAutoExposure = false;
	Aaa.bEnableFxaa = true;
	ApplyQualityPresetToPostProcess(EQualityPresetType::Aaa, 0.67f, Aaa);
	MAHO_TEST_CHECK(Context, Aaa.bEnableBloom && Aaa.bEnablePhysicalBloom);
	MAHO_TEST_CHECK(Context, Aaa.BloomThreshold == 1.0f && Aaa.BloomKnee == 0.5f);
	MAHO_TEST_CHECK(Context, Aaa.BloomIntensity == 0.04f && Aaa.BloomScatter == 0.65f
		&& Aaa.bBloomExposureThreshold);
	MAHO_TEST_CHECK(Context, Aaa.bAutoExposure && Aaa.bUseUeEyeAdaptation);
	MAHO_TEST_CHECK(Context, Aaa.KeyValue == 0.18f && Aaa.LowPercent == 0.10f
		&& Aaa.HighPercent == 0.95f);
	MAHO_TEST_CHECK(Context, Aaa.AdaptSpeedUp == 3.0f && Aaa.AdaptSpeedDown == 1.5f);
	MAHO_TEST_CHECK(Context, Aaa.EyeAdaptationStartDistance == 1.5f);
	MAHO_TEST_CHECK(Context, Aaa.MinEV100 == -4.0f && Aaa.MaxEV100 == 12.0f);
	MAHO_TEST_CHECK(Context, Aaa.bUseAcesColorGradingLut && Aaa.ToneMapper == EToneMapperType::ACESFitted);
	MAHO_TEST_CHECK(Context, Aaa.bEnableFilmCurve && Aaa.FilmSlope == 0.88f && Aaa.FilmToe == 0.55f
		&& Aaa.FilmShoulder == 0.26f && Aaa.FilmBlackClip == 0.0f && Aaa.FilmWhiteClip == 0.04f);
	MAHO_TEST_CHECK(Context, Aaa.BlueCorrection == 0.6f && Aaa.ExpandGamut == 1.0f
		&& Aaa.ToneCurveAmount == 1.0f && Aaa.DitherStrength == 1.0f);
	MAHO_TEST_CHECK(Context, Aaa.AntiAliasingType == EAntiAliasingType::Tsr && !Aaa.bEnableFxaa);
	MAHO_TEST_CHECK(Context, Aaa.Tsr.bEnabled && Aaa.Tsr.RenderScale == 0.67f);

	// ── (d) The budget preset is a no-op for Default and the complete AAA linkage otherwise. ────────
	{
		FSceneViewBudget Budget{};
		Budget.MaxViews = 2u;
		Budget.Clusters = 8u;
		Budget.RenderScale = 1.0f;
		const FSceneViewBudget Copy = Budget;
		ApplyQualityPresetToSceneBudget(EQualityPresetType::Default, 1.0f, Budget);
		MAHO_TEST_CHECK(Context, Budget.SkyAtmosphere == Copy.SkyAtmosphere
			&& Budget.VolumetricFog == Copy.VolumetricFog
			&& Budget.VolumetricFogTemporal == Copy.VolumetricFogTemporal);
		MAHO_TEST_CHECK(Context, Budget.RenderScale == 1.0f
			&& Budget.TemporalAAType == EAntiAliasingType::Taa
			&& Budget.TaaJitterPhases == KPostProcessDefaultJitterPhases);
		MAHO_TEST_CHECK(Context, !Budget.bUseQualityPresetPostProcess
			&& !Budget.bUsePostProcessParamsOverride);
	}
	{
		FSceneViewBudget Budget{};
		ApplyQualityPresetToSceneBudget(EQualityPresetType::Aaa, 0.67f, Budget);
		MAHO_TEST_CHECK(Context, Budget.SkyAtmosphere);
		MAHO_TEST_CHECK(Context, Budget.VolumetricFog && Budget.VolumetricFogTemporal
			&& Budget.FroxelFog.bEnable);
		MAHO_TEST_CHECK(Context, Budget.ScreenSpaceOcclusion.Gtao.Enabled
			&& Budget.ScreenSpaceOcclusion.ContactShadows.Enabled);
		MAHO_TEST_CHECK(Context, Budget.TemporalAA
			&& Budget.TemporalAAType == EAntiAliasingType::Tsr);
		MAHO_TEST_CHECK(Context, Budget.RenderScale == 0.67f);
		MAHO_TEST_CHECK(Context, Budget.TaaJitterPhases == 19u);
		MAHO_TEST_CHECK(Context, Budget.bUseQualityPresetPostProcess
			&& Budget.QualityPreset == EQualityPresetType::Aaa);
		MAHO_TEST_CHECK(Context, Budget.bUsePostProcessParamsOverride);
		MAHO_TEST_CHECK(Context, Budget.PostProcessParamsOverride.bEnablePhysicalBloom
			&& Budget.PostProcessParamsOverride.bUseUeEyeAdaptation
			&& Budget.PostProcessParamsOverride.bUseAcesColorGradingLut);
		MAHO_TEST_CHECK(Context, Budget.PostProcessParamsOverride.AntiAliasingType
				== EAntiAliasingType::Tsr
			&& Budget.PostProcessParamsOverride.Tsr.RenderScale == 0.67f);
	}

	// ── (e) The real-device full chain: low-res TSR -> physical Bloom -> UE exposure -> ACES LUT -> LDR. ──
	FPostProcessParams Params;
	ApplyQualityPresetToPostProcess(EQualityPresetType::Aaa, 0.67f, Params);
	Params.DitherStrength = 0.0f; // the GPU chain must be deterministic for this check
	FGpuFixture Fixture;
	constexpr std::uint32_t OutW = 96u;
	constexpr std::uint32_t OutH = 64u;
	MAHO_TEST_REQUIRE_MSG(Context, Fixture.Start(Context, OutW, OutH, Params, true), Fixture.Error);
	const std::uint32_t InW = Fixture.InWidth;
	const std::uint32_t InH = Fixture.InHeight;
	const std::size_t InCount = static_cast<std::size_t>(InW) * InH;
	const FMat4 Projection = MakeProjection(static_cast<float>(OutW) / static_cast<float>(OutH));
	const FMat4 CurrInvViewProj = PostProcessInvertMatrix(Projection);
	const FMat4 PrevViewProj = Projection;

	std::vector<float> Depths(InCount, 0.8f);
	std::vector<FVec2> Velocities(InCount, FVec2{ 0.0f, 0.0f });
	std::vector<FVec3> LowRes(InCount);
	std::vector<FVec3> History;
	std::vector<std::uint8_t> Ldr;
	bool bAllFinite = true;
	for (std::uint32_t Frame = 0; Frame < 4u; ++Frame)
	{
		// A moving luminance ramp: exercises histogram, Bloom threshold and the LUT sample in one pass.
		for (std::uint32_t Y = 0; Y < InH; ++Y)
		{
			for (std::uint32_t X = 0; X < InW; ++X)
			{
				const float Value = 0.02f + (static_cast<float>((X + Frame) % InW)
					/ static_cast<float>(InW)) * 4.0f;
				LowRes[(static_cast<std::size_t>(Y) * InW) + X] = FVec3{ Value, Value * 0.8f,
					Value * 0.6f };
			}
		}
		FPostProcessFrameDesc Desc{};
		Desc.CurrInvViewProj = CurrInvViewProj;
		Desc.PrevViewProj = PrevViewProj;
		Desc.JitterPixels = PostProcessHaltonJitter(Frame, 19u, InW, InH);
		Desc.PrevJitterPixels = (Frame == 0u) ? Desc.JitterPixels
			: PostProcessHaltonJitter(Frame - 1u, 19u, InW, InH);
		Desc.bResetTaaHistory = Frame == 0u;
		Desc.HistoryViewId = 0u;
		Desc.DeltaTimeSeconds = 1.0f / 30.0f;
		MAHO_TEST_REQUIRE_MSG(Context,
			Fixture.RunFrame(Desc, LowRes, Depths, Velocities, &History, &Ldr),
			"the AAA end-to-end frame failed");
		for (const FVec3& Pixel : History)
		{
			bAllFinite = bAllFinite && IsFinite(Pixel);
		}
	}
	MAHO_TEST_CHECK(Context, bAllFinite);
	const FPostProcessStats PostStats = Fixture.Post->GetStats();
	MAHO_TEST_CHECK_MSG(Context, PostStats.TsrReconstructionPasses > 0u && PostStats.BloomPrefilters > 0u
			&& PostStats.HistogramPasses > 0u && PostStats.ExposureAdapts > 0u && PostStats.ToneMapPasses > 0u,
		"the AAA chain must run TSR + physical Bloom + UE histogram/exposure + the LUT tone map");
	MAHO_TEST_CHECK_MSG(Context, Fixture.Post->GetTsrInternalWidth() == 65u
			&& Fixture.Post->GetTsrInternalHeight() == 43u,
		std::format("96x64 at 67% must render at 65x43, got {}x{}",
			Fixture.Post->GetTsrInternalWidth(), Fixture.Post->GetTsrInternalHeight()));
	MAHO_TEST_CHECK(Context, std::isfinite(Fixture.Exposure.Exposure)
		&& Fixture.Exposure.Exposure > 0.0f);

	Fixture.Stop(Context);
}

} // namespace

MAHO_TEST_CASE("PostProcess.PhysicalBloomEnergyAndSpread", PhysicalBloomEnergyAndSpread)
MAHO_TEST_CASE("PostProcess.HistogramAutoExposureConvergence", HistogramAutoExposureConvergence)
MAHO_TEST_CASE("PostProcess.AcesFilmicLutCurveAndRolloff", AcesFilmicLutCurveAndRolloff)
MAHO_TEST_CASE("PostProcess.TsrLowResUpscale67To100", TsrLowResUpscale67To100)
MAHO_TEST_CASE("PostProcess.QualityPresetAaaEndToEnd", QualityPresetAaaEndToEnd)
