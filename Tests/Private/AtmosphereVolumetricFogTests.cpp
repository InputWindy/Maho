/// @file
/// @brief `Atmosphere.SkyAndVolumetricFogDevice` -- the real-device contract of the physical sky
///        (Transmittance / SkyView / Camera Aerial Perspective LUTs) and the Froxel volumetric fog.
///
/// The case boots a headless Vulkan device, loads `ShaderLibrary.bin`, runs the plugin's own GPU
/// dispatch + readback path and grades physical laws on the pixels:
///
///   1. Physically monotone sky LUTs (finite, in range, zenith > horizon transmittance, Rayleigh blue
///      zenith > red, noon brighter than a low-sun dusk, AP transmittance non-increasing and
///      scattering accumulating along depth) plus the high-altitude (> top atmosphere) guard.
///   2. Froxel fog: Beer-Lambert transmittance per slice, monotone accumulating scattering, the
///      Henyey-Greenstein forward lobe, temporal reprojection reset/blend semantics and continuity
///      across the volume's far plane (no double-counted fog).
///   3. The off switches (`Froxel.bEnable = false`, no AP, no sky composite, zero density) reproduce
///      the input scene bit for bit, and the pipeline's new switches default to OFF.
///   4. `Atmosphere->Shutdown()` + `Render->Shutdown()` leave zero live GPU resources, zero reclaimed
///      leaks and zero validation errors/warnings after `ShutdownDevice`.
#include "TestFramework.h"
#include "PlayerTestProcess.h"

#include "../../Projects/DefaultGame/App/MahoGamePlayer/Private/RenderScenePipeline.h"

#include <Atmosphere/IAtmosphere.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <Runtime/EngineRuntime.h>
#include <Shader/IShaderProgramLibrary.h>
#include <ShaderRevision.generated.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace
{
using namespace Maho;
using namespace Maho::Test::PlayerProcess;

constexpr float kDegToRad = KPi / 180.0f;

// ── IEEE-754 binary16, the format every LUT / HDR target in this case uses ─────────────────────────

[[nodiscard]] std::uint16_t FloatToHalf(float Value)
{
	const std::uint32_t Bits = std::bit_cast<std::uint32_t>(Value);
	const std::uint32_t Sign = (Bits >> 16) & 0x8000u;
	const std::uint32_t AbsBits = Bits & 0x7FFFFFFFu;
	if (AbsBits == 0u)
	{
		return static_cast<std::uint16_t>(Sign);
	}
	const std::int32_t Exponent = static_cast<std::int32_t>((AbsBits >> 23) & 0xFFu) - 127;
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

[[nodiscard]] std::uint16_t LoadHalf(const std::byte* Bytes)
{
	std::uint16_t Value = 0;
	std::memcpy(&Value, Bytes, sizeof(Value));
	return Value;
}

// ── Decoded HDR image ──────────────────────────────────────────────────────────────────────────────

struct FAtmoTexel
{
	float R{}, G{}, B{}, A{};
};

struct FHdrImage
{
	std::uint32_t Width{}, Height{}, Depth{};
	std::vector<FAtmoTexel> Texels;

	[[nodiscard]] const FAtmoTexel& At(std::uint32_t X, std::uint32_t Y, std::uint32_t Z = 0u) const
	{
		return Texels[(static_cast<std::size_t>(Z) * Height + Y) * Width + X];
	}
};

[[nodiscard]] FHdrImage DecodeHdr(std::span<const std::byte> Bytes, std::uint32_t Width,
	std::uint32_t Height, std::uint32_t Depth)
{
	FHdrImage Image;
	Image.Width = Width;
	Image.Height = Height;
	Image.Depth = Depth;
	const std::size_t Count = static_cast<std::size_t>(Width) * Height * Depth;
	if (Bytes.size() < Count * 8u)
	{
		return Image;
	}
	Image.Texels.resize(Count);
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		const std::byte* Pixel = Bytes.data() + Index * 8u;
		Image.Texels[Index] = FAtmoTexel{ HalfToFloat(LoadHalf(Pixel)),
			HalfToFloat(LoadHalf(Pixel + 2u)), HalfToFloat(LoadHalf(Pixel + 4u)),
			HalfToFloat(LoadHalf(Pixel + 6u)) };
	}
	return Image;
}

[[nodiscard]] float Luminance(const FAtmoTexel& Texel) noexcept
{
	return 0.2126f * Texel.R + 0.7152f * Texel.G + 0.0722f * Texel.B;
}

[[nodiscard]] bool AllFiniteNonNegative(const FHdrImage& Image)
{
	for (const FAtmoTexel& Texel : Image.Texels)
	{
		if (!std::isfinite(Texel.R) || !std::isfinite(Texel.G) || !std::isfinite(Texel.B)
			|| !std::isfinite(Texel.A) || Texel.R < 0.0f || Texel.G < 0.0f || Texel.B < 0.0f)
		{
			return false;
		}
	}
	return true;
}

[[nodiscard]] bool AllAlphaInUnitRange(const FHdrImage& Image)
{
	for (const FAtmoTexel& Texel : Image.Texels)
	{
		if (!std::isfinite(Texel.A) || Texel.A < 0.0f || Texel.A > 1.0f)
		{
			return false;
		}
	}
	return true;
}

[[nodiscard]] bool AllTransmittanceInUnitRange(const FHdrImage& Image)
{
	for (const FAtmoTexel& Texel : Image.Texels)
	{
		if (!std::isfinite(Texel.R) || !std::isfinite(Texel.G) || !std::isfinite(Texel.B)
			|| Texel.R < 0.0f || Texel.R > 1.0f || Texel.G < 0.0f || Texel.G > 1.0f
			|| Texel.B < 0.0f || Texel.B > 1.0f)
		{
			return false;
		}
	}
	return true;
}

// ── Camera / LUT parameter helpers ─────────────────────────────────────────────────────────────────

[[nodiscard]] FVec3 SunAt(float ElevationRadians)
{
	return FVec3{ std::cos(ElevationRadians), std::sin(ElevationRadians), 0.0f }.Normalized();
}

[[nodiscard]] FAtmosphereParams MakeParams(float ElevationRadians, float Illuminance)
{
	FAtmosphereParams Params{};
	Params.SunDirection = SunAt(ElevationRadians);
	Params.SunIlluminance = FVec3{ Illuminance, Illuminance, Illuminance };
	return Params;
}

[[nodiscard]] FAtmosphereFrameDesc MakeCameraFrame(std::uint32_t Width, std::uint32_t Height,
	const FVec3& Eye, const FVec3& Target, float FovYRadians, float NearZ, float FarZ)
{
	const FMat4 View = FMat4::LookAt(Eye, Target, FVec3{ 0.0f, 1.0f, 0.0f });
	const FMat4 Projection = FMat4::Perspective(FovYRadians,
		static_cast<float>(Width) / static_cast<float>(Height), NearZ, FarZ);
	FAtmosphereFrameDesc Desc{};
	Desc.ViewProj = Projection * View;
	Desc.CameraPosition = Eye;
	Desc.CameraRight = FVec3{ View.At(0, 0), View.At(1, 0), View.At(2, 0) };
	Desc.CameraUp = FVec3{ View.At(0, 1), View.At(1, 1), View.At(2, 1) };
	Desc.CameraForward = FVec3{ -View.At(0, 2), -View.At(1, 2), -View.At(2, 2) };
	const float TanHalfY = std::tan(FovYRadians * 0.5f);
	Desc.TanHalfFovY = TanHalfY;
	Desc.TanHalfFovX = TanHalfY * static_cast<float>(Width) / static_cast<float>(Height);
	Desc.NearZ = NearZ;
	Desc.FarZ = FarZ;
	Desc.ViewportWidth = Width;
	Desc.ViewportHeight = Height;
	return Desc;
}

/// The exact GLSL `AtmosphereViewRay`: forward + right*tanX*ndc.x - up*tanY*ndc.y (Vulkan NDC y down).
[[nodiscard]] FVec3 PixelRay(const FAtmosphereFrameDesc& Frame, std::uint32_t X, std::uint32_t Y)
{
	const float U = (static_cast<float>(X) + 0.5f) / static_cast<float>(Frame.ViewportWidth);
	const float V = (static_cast<float>(Y) + 0.5f) / static_cast<float>(Frame.ViewportHeight);
	const FVec3 Ray = Frame.CameraForward
		+ Frame.CameraRight * ((U * 2.0f - 1.0f) * Frame.TanHalfFovX)
		- Frame.CameraUp * ((V * 2.0f - 1.0f) * Frame.TanHalfFovY);
	return Ray.Normalized();
}

/// Reverse-Z depth (near 1.0, far 0.0) for a requested linear view depth.
[[nodiscard]] float ReverseZDepth(float ViewDepth, float NearZ, float FarZ)
{
	const float Safe = (std::max)(ViewDepth, NearZ * 1.0001f);
	const float Depth = (NearZ * FarZ / Safe - NearZ) / (FarZ - NearZ);
	return (std::max)(0.0f, (std::min)(Depth, 1.0f));
}

// ── Device fixture ─────────────────────────────────────────────────────────────────────────────────

[[nodiscard]] bool WaitForEpoch(IRHI& Rhi, std::uint64_t Epoch)
{
	if (Epoch == 0u)
	{
		return false;
	}
	const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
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

[[nodiscard]] std::vector<std::byte> MakeHdrBytes(std::span<const FVec3> Colors)
{
	std::vector<std::uint16_t> Half(Colors.size() * 4u);
	for (std::size_t Index = 0; Index < Colors.size(); ++Index)
	{
		Half[Index * 4u + 0u] = FloatToHalf(Colors[Index].X);
		Half[Index * 4u + 1u] = FloatToHalf(Colors[Index].Y);
		Half[Index * 4u + 2u] = FloatToHalf(Colors[Index].Z);
		Half[Index * 4u + 3u] = FloatToHalf(1.0f);
	}
	std::vector<std::byte> Bytes(Half.size() * sizeof(std::uint16_t));
	std::memcpy(Bytes.data(), Half.data(), Bytes.size());
	return Bytes;
}

struct FDevice
{
	FEngineRuntime Runtime;
	IRHI* Rhi = nullptr;
	IRenderService* Render = nullptr;
	IAtmosphereService* Atmosphere = nullptr;
	FRHIBufferHandle ReadBuffer{};
	std::uint32_t SlotCursor = 0;
	std::string Error;

	bool Start(Test::FCaseContext& Context)
	{
		FEngineConfig Config;
		Config.NumWorkers = 2;
		Config.FramesInFlight = 2;
		Config.StartupModules = { "Paths", "Config", "Log", "Platform", "ShaderProgram", "RHI",
			"Render", "Atmosphere" };
		if (!Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config))
		{
			return false;
		}
		Rhi = GetRHI();
		Render = GetRenderService();
		Atmosphere = GetAtmosphere();
		auto* Pool = Runtime.GetWorkerPool();
		auto* Library = GetShaderProgramLibrary();
		if (Rhi == nullptr || Render == nullptr || Atmosphere == nullptr || Pool == nullptr
			|| Library == nullptr)
		{
			return false;
		}
		const auto ShaderPath = GetExecutableDirectory() / "ShaderLibrary.bin";
		if (!Library->LoadLibraryFromFile(WideToUtf8(ShaderPath.wstring()), KShaderRevision, &Error))
		{
			return false;
		}
		if (!Rhi->InitializeForPlatform(2, Pool->GetParallelSlotCount()) || !Rhi->IsHeadless()
			|| !Render->Initialize(*Pool, 2))
		{
			return false;
		}
		FRHIBufferDesc ReadDesc{};
		ReadDesc.SizeBytes = 1u << 20;
		ReadDesc.Usage = ERHIBufferUsage::TransferDst;
		ReadDesc.Memory = ERHIMemoryUsage::GpuToCpu;
		ReadDesc.DebugName = "AtmosphereFogTest.Readback";
		ReadBuffer = Rhi->CreateBuffer(ReadDesc);
		return ReadBuffer.IsValid();
	}

	bool RunFrame(const std::function<bool(IRHICommandList&)>& Record)
	{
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
		const bool bRecorded = Record(*List);
		if (!bRecorded)
		{
			List->FailRecording();
		}
		List->End();
		if (!bRecorded || !List->IsRecordingValid())
		{
			return false;
		}
		const FRHICommandListHandle Handle = List->GetHandle();
		FRHIFrameReceipt Receipt{};
		if (!Rhi->SubmitFrameAndPresent(Slot, std::span<const FRHICommandListHandle>(&Handle, 1), {},
			&Receipt))
		{
			return false;
		}
		return WaitForEpoch(*Rhi, Receipt.Epoch);
	}

	/// Records `Record`, copies `Texture` (currently in `State`) into the readback buffer and restores
	/// the state the module tracks, then waits for the epoch and reads the bytes.
	bool FrameWithCopy(const std::function<bool(IRHICommandList&)>& Record, FRHITextureHandle Texture,
		ERHITextureState State, std::size_t Bytes, std::vector<std::byte>& OutRaw)
	{
		if (!ReadBuffer.IsValid() || Bytes > (1u << 20))
		{
			return false;
		}
		const bool Ok = RunFrame([&](IRHICommandList& List)
		{
			if (!Record(List))
			{
				return false;
			}
			List.TransitionTexture(Texture, State, ERHITextureState::TransferSrc);
			List.CopyTextureToBuffer(Texture, ReadBuffer);
			List.TransitionTexture(Texture, ERHITextureState::TransferSrc, State);
			return true;
		});
		if (!Ok)
		{
			return false;
		}
		OutRaw.resize(Bytes);
		return Rhi->ReadbackBuffer(ReadBuffer, std::span<std::byte>(OutRaw.data(), OutRaw.size()));
	}

	/// Runs `ApplyFog` over a freshly uploaded scene colour + Reverse-Z depth and returns the HDR
	/// readback bytes (RGBA16F, width*height*8).
	bool ApplyFog(const FAtmosphereFrameDesc& Frame, bool bCompositeSky, bool bApplyAerialPerspective,
		std::span<const FVec3> Colors, std::span<const float> Depths,
		std::vector<std::byte>& OutRaw)
	{
		const std::uint32_t Width = Frame.ViewportWidth;
		const std::uint32_t Height = Frame.ViewportHeight;
		const std::size_t Count = static_cast<std::size_t>(Width) * Height;
		if (!Width || !Height || Colors.size() != Count || Depths.size() != Count)
		{
			return false;
		}
		FRHITextureDesc ColorDesc{};
		ColorDesc.Width = Width;
		ColorDesc.Height = Height;
		ColorDesc.Format = ERHIFormat::R16G16B16A16_SFloat;
		ColorDesc.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
		ColorDesc.DebugName = "AtmosphereFogTest.Scene";
		FRHITextureDesc DepthDesc{};
		DepthDesc.Width = Width;
		DepthDesc.Height = Height;
		DepthDesc.Format = ERHIFormat::R32_SFloat;
		DepthDesc.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
		DepthDesc.DebugName = "AtmosphereFogTest.Depth";
		FRHITextureDesc OutputDesc{};
		OutputDesc.Width = Width;
		OutputDesc.Height = Height;
		OutputDesc.Format = ERHIFormat::R16G16B16A16_SFloat;
		OutputDesc.Usage = ERHITextureUsage::ColorAttachment | ERHITextureUsage::TransferSrc;
		OutputDesc.DebugName = "AtmosphereFogTest.Fogged";
		const FRHITextureHandle Scene = Rhi->CreateTexture(ColorDesc);
		const FRHITextureHandle Depth = Rhi->CreateTexture(DepthDesc);
		const FRHITextureHandle Output = Rhi->CreateTexture(OutputDesc);
		if (!Scene.IsValid() || !Depth.IsValid() || !Output.IsValid())
		{
			if (Scene.IsValid()) Rhi->DestroyTexture(Scene);
			if (Depth.IsValid()) Rhi->DestroyTexture(Depth);
			if (Output.IsValid()) Rhi->DestroyTexture(Output);
			return false;
		}
		const std::vector<std::byte> ColorBytes = MakeHdrBytes(Colors);
		const bool bUploaded = Rhi->UploadTexture(Scene, std::span<const std::byte>(ColorBytes.data(),
				ColorBytes.size()))
			&& Rhi->UploadTexture(Depth,
				std::as_bytes(std::span<const float>(Depths.data(), Depths.size())));
		if (!bUploaded)
		{
			Rhi->DestroyTexture(Scene);
			Rhi->DestroyTexture(Depth);
			Rhi->DestroyTexture(Output);
			return false;
		}
		bool bOutputInitialized = false;
		const bool Ok = FrameWithCopy([&](IRHICommandList& List)
		{
			if (!bOutputInitialized)
			{
				List.TransitionTexture(Output, ERHITextureState::Undefined,
					ERHITextureState::ColorAttachment);
				bOutputInitialized = true;
			}
			FAtmosphereFogPassDesc Desc{};
			Desc.Frame = Frame;
			Desc.SceneColor = Scene;
			Desc.DepthTexture = Depth;
			Desc.ColorTarget = Output;
			Desc.ColorFormat = ERHIFormat::R16G16B16A16_SFloat;
			Desc.bCompositeSkyOnFarDepth = bCompositeSky;
			Desc.bApplyAerialPerspective = bApplyAerialPerspective;
			return Atmosphere->RecordApplyFog(*Rhi, List, Desc);
		}, Output, ERHITextureState::ColorAttachment, Count * 8u, OutRaw);
		Rhi->DestroyTexture(Scene);
		Rhi->DestroyTexture(Depth);
		Rhi->DestroyTexture(Output);
		return Ok;
	}

	void DisposeBuffer()
	{
		if (Rhi != nullptr && ReadBuffer.IsValid())
		{
			Rhi->DestroyBuffer(ReadBuffer);
		}
		ReadBuffer = {};
	}
};

struct FBakedLuts
{
	FHdrImage Transmittance;
	FHdrImage SkyView;
	FHdrImage Aerial;
};

[[nodiscard]] bool BakeLuts(FDevice& Device, const FAtmosphereParams& Params,
	const FAtmosphereFrameDesc& Frame, FBakedLuts& Out)
{
	if (Device.Atmosphere == nullptr || Device.Rhi == nullptr)
	{
		return false;
	}
	Device.Atmosphere->SetParams(Params);
	const FAtmosphereConfig Config = Device.Atmosphere->GetConfig();
	Out = {};
	std::vector<std::byte> Raw;
	if (!Device.FrameWithCopy([&](IRHICommandList& List)
		{
			return Device.Atmosphere->UpdatePrecomputedLuts(*Device.Rhi, List);
		}, Device.Atmosphere->GetTransmittanceLut(), ERHITextureState::ShaderRead,
		static_cast<std::size_t>(Config.TransmittanceWidth) * Config.TransmittanceHeight * 8u, Raw))
	{
		return false;
	}
	Out.Transmittance = DecodeHdr(Raw, Config.TransmittanceWidth, Config.TransmittanceHeight, 1u);
	Raw.clear();
	if (!Device.FrameWithCopy([&](IRHICommandList& List)
		{
			(void)List;
			return true;
		}, Device.Atmosphere->GetSkyViewLut(), ERHITextureState::ShaderRead,
		static_cast<std::size_t>(Config.SkyViewWidth) * Config.SkyViewHeight * 8u, Raw))
	{
		return false;
	}
	Out.SkyView = DecodeHdr(Raw, Config.SkyViewWidth, Config.SkyViewHeight, 1u);
	Raw.clear();
	FAtmosphereFrameDesc ApFrame = Frame;
	ApFrame.SunDirection = Params.SunDirection;
	ApFrame.SunIlluminance = Params.SunIlluminance;
	if (!Device.FrameWithCopy([&](IRHICommandList& List)
		{
			return Device.Atmosphere->RenderAerialPerspectiveVolume(ApFrame, *Device.Rhi, List);
		}, Device.Atmosphere->GetAerialPerspectiveLut(), ERHITextureState::ShaderRead,
		static_cast<std::size_t>(Config.AerialPerspective.GridWidth) * Config.AerialPerspective.GridHeight
			* Config.AerialPerspective.GridDepth * 8u, Raw))
	{
		return false;
	}
	Out.Aerial = DecodeHdr(Raw, Config.AerialPerspective.GridWidth, Config.AerialPerspective.GridHeight,
		Config.AerialPerspective.GridDepth);
	return true;
}

// ── 1) Sky LUT physics ─────────────────────────────────────────────────────────────────────────────

void CheckSkyLutRanges(Test::FCaseContext& Context, const FBakedLuts& Luts, const char* Label)
{
	const std::string Tag = Label;
	MAHO_TEST_CHECK_MSG(Context, AllFiniteNonNegative(Luts.Transmittance),
		Tag + ": TransmittanceLut must be finite and non-negative");
	MAHO_TEST_CHECK_MSG(Context, AllTransmittanceInUnitRange(Luts.Transmittance),
		Tag + ": TransmittanceLut must lie in [0, 1]");
	MAHO_TEST_CHECK_MSG(Context, AllFiniteNonNegative(Luts.SkyView),
		Tag + ": SkyViewLut must be finite and non-negative");
	MAHO_TEST_CHECK_MSG(Context, AllFiniteNonNegative(Luts.Aerial),
		Tag + ": AerialPerspectiveLut must be finite and non-negative");
	MAHO_TEST_CHECK_MSG(Context, AllAlphaInUnitRange(Luts.Aerial),
		Tag + ": AerialPerspectiveLut alpha must lie in [0, 1]");
}

void CheckAerialMonotonicity(Test::FCaseContext& Context, const FBakedLuts& Luts, const char* Label)
{
	const std::string Tag = Label;
	const std::uint32_t X = Luts.Aerial.Width / 2u;
	const std::uint32_t Y = Luts.Aerial.Height / 2u;
	const FAtmoTexel& Near = Luts.Aerial.At(X, Y, 0u);
	float PreviousAlpha = Near.A;
	float PreviousR = Near.R;
	float PreviousG = Near.G;
	float PreviousB = Near.B;
	bool bAlphaNonIncreasing = true;
	bool bScatterNonDecreasing = true;
	for (std::uint32_t Z = 1u; Z < Luts.Aerial.Depth; ++Z)
	{
		const FAtmoTexel& Texel = Luts.Aerial.At(X, Y, Z);
		bAlphaNonIncreasing = bAlphaNonIncreasing && Texel.A <= PreviousAlpha + 1.0e-5f;
		bScatterNonDecreasing = bScatterNonDecreasing && Texel.R + 1.0e-5f >= PreviousR
			&& Texel.G + 1.0e-5f >= PreviousG && Texel.B + 1.0e-5f >= PreviousB;
		PreviousAlpha = Texel.A;
		PreviousR = Texel.R;
		PreviousG = Texel.G;
		PreviousB = Texel.B;
	}
	const FAtmoTexel& Far = Luts.Aerial.At(X, Y, Luts.Aerial.Depth - 1u);
	MAHO_TEST_CHECK_MSG(Context, bAlphaNonIncreasing,
		Tag + ": AP transmittance must be non-increasing along depth");
	MAHO_TEST_CHECK_MSG(Context, bScatterNonDecreasing,
		Tag + ": AP scattering must be non-decreasing along depth");
	MAHO_TEST_CHECK_MSG(Context, Far.A < Near.A,
		Tag + ": the far AP slice must transmit less than the near slice");
	MAHO_TEST_CHECK_MSG(Context, Luminance(Far) > Luminance(Near),
		Tag + ": the far AP slice must accumulate more scattering than the near slice");
}

void SkyAtmosphereLuts(Test::FCaseContext& Context, FDevice& Device)
{
	const FAtmosphereConfig Config = Device.Atmosphere->GetConfig();
	const FAtmosphereFrameDesc LutFrame = MakeCameraFrame(32u, 32u, FVec3{ 0.0f, 0.0f, 0.0f },
		FVec3{ 0.0f, 0.0f, -100.0f }, KPi / 3.0f, 0.1f, 100000.0f);

	FBakedLuts Noon;
	FBakedLuts Dusk;
	FBakedLuts High;
	MAHO_TEST_REQUIRE_MSG(Context, BakeLuts(Device, MakeParams(45.0f * kDegToRad, 20.0f), LutFrame, Noon),
		"the noon LUT bake failed");
	MAHO_TEST_REQUIRE_MSG(Context, BakeLuts(Device, MakeParams(5.0f * kDegToRad, 20.0f), LutFrame, Dusk),
		"the dusk LUT bake failed");
	FAtmosphereParams HighParams = MakeParams(30.0f * kDegToRad, 20.0f);
	HighParams.CameraAltitudeKm = 120.0f; // above the 100 km top of the atmosphere
	MAHO_TEST_REQUIRE_MSG(Context, BakeLuts(Device, HighParams, LutFrame, High),
		"the high-altitude LUT bake failed");

	CheckSkyLutRanges(Context, Noon, "noon");
	CheckSkyLutRanges(Context, Dusk, "dusk");
	CheckSkyLutRanges(Context, High, "high-altitude/horizon");
	CheckAerialMonotonicity(Context, Noon, "noon");
	CheckAerialMonotonicity(Context, Dusk, "dusk");

	// Transmittance along the planet's surface: a longer airmass (horizon) attenuates more than the zenith.
	const FAtmoTexel& Zenith = Noon.Transmittance.At(0u, Config.TransmittanceHeight - 1u);
	const FAtmoTexel& Horizon = Noon.Transmittance.At(0u, Config.TransmittanceHeight / 2u);
	MAHO_TEST_CHECK_MSG(Context, Zenith.R > Horizon.R && Zenith.G > Horizon.G && Zenith.B > Horizon.B,
		"Transmittance must be larger at the zenith than at the horizon");

	// Rayleigh scattering makes the noon zenith blue-dominated, and a low sun is dimmer at the zenith.
	const FAtmoTexel& NoonZenith = Noon.SkyView.At(Config.SkyViewWidth / 2u, Config.SkyViewHeight - 1u);
	const FAtmoTexel& DuskZenith = Dusk.SkyView.At(Config.SkyViewWidth / 2u, Config.SkyViewHeight - 1u);
	MAHO_TEST_CHECK_MSG(Context, NoonZenith.B > NoonZenith.R,
		"the noon SkyView zenith must be Rayleigh blue-dominated (B > R)");
	MAHO_TEST_CHECK_MSG(Context, Luminance(NoonZenith) > Luminance(DuskZenith),
		"the noon zenith must be brighter than a low-sun dusk zenith");
}

// ── 2) Froxel volumetric fog ───────────────────────────────────────────────────────────────────────

[[nodiscard]] bool AllFroxelValid(const FHdrImage& Image)
{
	for (const FAtmoTexel& Texel : Image.Texels)
	{
		if (!std::isfinite(Texel.R) || !std::isfinite(Texel.G) || !std::isfinite(Texel.B)
			|| !std::isfinite(Texel.A) || Texel.R < 0.0f || Texel.G < 0.0f || Texel.B < 0.0f
			|| !(Texel.A > 0.0f) || Texel.A > 1.0f)
		{
			return false;
		}
	}
	return true;
}

void FroxelVolumePhysics(Test::FCaseContext& Context, FDevice& Device)
{
	FHeightFogParams Fog{};
	Fog.BaseDensity = 0.02f;
	Fog.HeightFalloff = 0.0f;
	Fog.ReferenceHeight = 0.0f;
	Fog.StartDistance = 0.0f;
	Fog.MaxOpacity = 1.0f;
	Fog.InscatteringColor = FVec3{ 0.0f, 0.0f, 0.0f };
	Fog.DirectionalInscatteringColor = FVec3{ 0.0f, 0.0f, 0.0f };
	Device.Atmosphere->SetHeightFogParams(Fog);
	Device.Atmosphere->SetParams(MakeParams(30.0f * kDegToRad, 10.0f));

	FAtmosphereFrameDesc Frame = MakeCameraFrame(32u, 32u, FVec3{ 0.0f, 0.0f, 0.0f },
		FVec3{ 0.0f, 0.0f, -100.0f }, 120.0f * kDegToRad, 1.0f, 1000.0f);
	Frame.SunDirection = FVec3{ 1.0f, 0.0f, 0.0f };
	Frame.SunIlluminance = FVec3{ 10.0f, 10.0f, 10.0f };
	Frame.Fog = Fog;
	Frame.MieAnisotropyG = 0.8f;
	Frame.bEnableTemporalReprojection = false;
	Frame.FrameIndex = 0u;

	const FAtmosphereConfig Live = Device.Atmosphere->GetConfig();
	const std::uint32_t GridWidth = Live.Froxel.GridWidth;
	const std::uint32_t GridHeight = Live.Froxel.GridHeight;
	const std::uint32_t GridDepth = Live.Froxel.GridDepth;
	std::vector<std::byte> Raw;
	MAHO_TEST_REQUIRE_MSG(Context, Device.FrameWithCopy([&](IRHICommandList& List)
	{
		return Device.Atmosphere->RenderFroxelVolume(Frame, *Device.Rhi, List);
	}, Device.Atmosphere->GetFroxelIntegrated(), ERHITextureState::ShaderRead,
		static_cast<std::size_t>(GridWidth) * GridHeight * GridDepth * 8u, Raw),
		"the Froxel volume frame failed");
	const FHdrImage Integrated = DecodeHdr(Raw, GridWidth, GridHeight, GridDepth);
	MAHO_TEST_CHECK_MSG(Context, AllFroxelValid(Integrated),
		"FroxelIntegrated must be finite with transmittance in (0, 1] and non-negative scattering");

	// Beer-Lambert along one column: alpha(Z) = exp(-sigma * (z(Z+1) - Near)).
	const std::uint32_t ColumnX = GridWidth / 2u;
	const std::uint32_t ColumnY = GridHeight / 2u;
	float PreviousAlpha = 1.0f;
	float PreviousR = 0.0f;
	float PreviousG = 0.0f;
	float PreviousB = 0.0f;
	bool bStrictAlpha = true;
	bool bScatterMonotone = true;
	bool bBeerLambert = true;
	for (std::uint32_t Z = 0u; Z < GridDepth; ++Z)
	{
		const FAtmoTexel& Texel = Integrated.At(ColumnX, ColumnY, Z);
		const float SliceEnd = Device.Atmosphere->ComputeFroxelSliceDistanceCpu(Live.Froxel,
			static_cast<float>(Z + 1u));
		const float Expected = std::exp(-Fog.BaseDensity
			* (SliceEnd - Live.Froxel.NearMeters));
		bStrictAlpha = bStrictAlpha && Texel.A < PreviousAlpha - 1.0e-6f;
		bScatterMonotone = bScatterMonotone && Texel.R + 1.0e-5f >= PreviousR
			&& Texel.G + 1.0e-5f >= PreviousG && Texel.B + 1.0e-5f >= PreviousB;
		bBeerLambert = bBeerLambert && std::fabs(Texel.A - Expected) <= 2.0e-3f;
		PreviousAlpha = Texel.A;
		PreviousR = Texel.R;
		PreviousG = Texel.G;
		PreviousB = Texel.B;
	}
	MAHO_TEST_CHECK_MSG(Context, bStrictAlpha,
		"Froxel transmittance must strictly decrease along the exponential depth slices");
	MAHO_TEST_CHECK_MSG(Context, bScatterMonotone,
		"Froxel accumulated scattering must be monotone non-decreasing");
	MAHO_TEST_CHECK_MSG(Context, bBeerLambert,
		"Froxel transmittance must match Beer-Lambert exp(-sigma * (z - z_near))");

	// Henyey-Greenstein directionality: the column looking towards the sun (right, +X) scatters
	// strictly more than the column looking away from it (left).
	const FAtmoTexel& TowardsSun = Integrated.At(GridWidth - 1u, GridHeight / 2u, GridDepth - 1u);
	const FAtmoTexel& AwayFromSun = Integrated.At(0u, GridHeight / 2u, GridDepth - 1u);
	MAHO_TEST_CHECK_MSG(Context, Luminance(TowardsSun) > Luminance(AwayFromSun),
		"HG(g=0.8) must make the sun-facing Froxel column scatter more than the away-facing column");
}

void FroxelTemporalReprojection(Test::FCaseContext& Context, FDevice& Device)
{
	FHeightFogParams Fog{};
	Fog.BaseDensity = 0.02f;
	Fog.HeightFalloff = 0.0f;
	Fog.StartDistance = 0.0f;
	Fog.InscatteringColor = FVec3{ 0.0f, 0.0f, 0.0f };
	Fog.DirectionalInscatteringColor = FVec3{ 0.0f, 0.0f, 0.0f };
	Device.Atmosphere->SetHeightFogParams(Fog);
	Device.Atmosphere->SetParams(MakeParams(30.0f * kDegToRad, 10.0f));

	FAtmosphereFrameDesc Frame = MakeCameraFrame(32u, 32u, FVec3{ 0.0f, 0.0f, 0.0f },
		FVec3{ 0.0f, 0.0f, -100.0f }, 90.0f * kDegToRad, 1.0f, 1000.0f);
	Frame.SunDirection = FVec3{ 0.0f, 1.0f, 0.0f };
	Frame.SunIlluminance = FVec3{ 10.0f, 10.0f, 10.0f };
	Frame.Fog = Fog;
	Frame.bEnableTemporalReprojection = true;
	Frame.bResetVolumetricFogHistory = false;
	Frame.FrameIndex = 0u;
	Frame.PrevViewProj = Frame.ViewProj;

	const FAtmosphereConfig Live = Device.Atmosphere->GetConfig();
	const std::size_t Bytes = static_cast<std::size_t>(Live.Froxel.GridWidth) * Live.Froxel.GridHeight
		* Live.Froxel.GridDepth * 8u;
	std::vector<std::byte> Raw;
	MAHO_TEST_REQUIRE_MSG(Context, Device.FrameWithCopy([&](IRHICommandList& List)
	{
		return Device.Atmosphere->RenderFroxelVolume(Frame, *Device.Rhi, List);
	}, Device.Atmosphere->GetFroxelIntegrated(), ERHITextureState::ShaderRead, Bytes, Raw),
		"temporal frame 0 failed");
	MAHO_TEST_CHECK_MSG(Context, Device.Atmosphere->WasFroxelHistoryReset(),
		"frame 0 must adopt the current volume (history reset)");
	MAHO_TEST_CHECK_MSG(Context, AllFroxelValid(DecodeHdr(Raw, Live.Froxel.GridWidth,
		Live.Froxel.GridHeight, Live.Froxel.GridDepth)),
		"temporal frame 0 readback must be finite");

	Frame.FrameIndex = 1u;
	Raw.clear();
	MAHO_TEST_REQUIRE_MSG(Context, Device.FrameWithCopy([&](IRHICommandList& List)
	{
		return Device.Atmosphere->RenderFroxelVolume(Frame, *Device.Rhi, List);
	}, Device.Atmosphere->GetFroxelIntegrated(), ERHITextureState::ShaderRead, Bytes, Raw),
		"temporal frame 1 failed");
	MAHO_TEST_CHECK_MSG(Context, !Device.Atmosphere->WasFroxelHistoryReset(),
		"frame 1 must blend the reprojected history (no reset)");
	MAHO_TEST_CHECK_MSG(Context, Device.Atmosphere->GetStats().FroxelTemporalResolves >= 2u,
		"two temporal frames must record at least two temporal resolves");
	MAHO_TEST_CHECK_MSG(Context, AllFroxelValid(DecodeHdr(Raw, Live.Froxel.GridWidth,
		Live.Froxel.GridHeight, Live.Froxel.GridDepth)),
		"temporal frame 1 readback must be finite");
}

void FroxelFarPlaneContinuity(Test::FCaseContext& Context, FDevice& Device)
{
	FHeightFogParams Fog{};
	Fog.BaseDensity = 0.02f;
	Fog.HeightFalloff = 0.0f;
	Fog.ReferenceHeight = 0.0f;
	Fog.StartDistance = 0.0f;
	Fog.InscatteringColor = FVec3{ 0.1f, 0.1f, 0.1f };
	Fog.DirectionalInscatteringColor = FVec3{ 0.0f, 0.0f, 0.0f };
	Device.Atmosphere->SetHeightFogParams(Fog);
	Device.Atmosphere->SetParams(MakeParams(30.0f * kDegToRad, 10.0f));

	constexpr std::uint32_t Width = 8u;
	constexpr std::uint32_t Height = 2u;
	FAtmosphereFrameDesc Frame = MakeCameraFrame(Width, Height, FVec3{ 0.0f, 0.0f, 0.0f },
		FVec3{ 0.0f, 0.0f, -100.0f }, 5.0f * kDegToRad, 0.5f, 1000.0f);
	Frame.SunDirection = FVec3{ 0.0f, 1.0f, 0.0f };
	Frame.SunIlluminance = FVec3{ 0.0f, 0.0f, 0.0f };
	Frame.Fog = Fog;
	Frame.bEnableTemporalReprojection = false;
	Frame.FrameIndex = 0u;

	const FAtmosphereConfig Live = Device.Atmosphere->GetConfig();
	MAHO_TEST_REQUIRE_MSG(Context, Device.RunFrame([&](IRHICommandList& List)
	{
		return Device.Atmosphere->RenderFroxelVolume(Frame, *Device.Rhi, List);
	}), "the continuity Froxel volume failed");

	const float FarMeters = Live.Froxel.FarMeters;
	std::vector<FVec3> Colors(static_cast<std::size_t>(Width) * Height, FVec3{ 0.5f, 0.5f, 0.5f });
	std::vector<float> Depths(Colors.size());
	for (std::uint32_t Y = 0u; Y < Height; ++Y)
	{
		for (std::uint32_t X = 0u; X < Width; ++X)
		{
			const float Target = (X < Width / 2u) ? (FarMeters - 0.5f) : (FarMeters + 0.5f);
			const FVec3 Ray = PixelRay(Frame, X, Y);
			const float ForwardDot = Ray.Dot(Frame.CameraForward);
			Depths[static_cast<std::size_t>(Y) * Width + X] = ReverseZDepth(Target * ForwardDot,
				Frame.NearZ, Frame.FarZ);
		}
	}
	std::vector<std::byte> Raw;
	MAHO_TEST_REQUIRE_MSG(Context, Device.ApplyFog(Frame, false, false, Colors, Depths, Raw),
		"the continuity ApplyFog frame failed");
	const FHdrImage Image = DecodeHdr(Raw, Width, Height, 1u);
	MAHO_TEST_CHECK_MSG(Context, AllFiniteNonNegative(Image), "the continuity image must be finite");
	FAtmoTexel Left{};
	FAtmoTexel Right{};
	for (std::uint32_t Y = 0u; Y < Height; ++Y)
	{
		for (std::uint32_t X = 0u; X < Width; ++X)
		{
			const FAtmoTexel& Texel = Image.At(X, Y);
			FAtmoTexel& Sum = (X < Width / 2u) ? Left : Right;
			Sum.R += Texel.R;
			Sum.G += Texel.G;
			Sum.B += Texel.B;
		}
	}
	const float Scale = 1.0f / static_cast<float>((Width / 2u) * Height);
	Left.R *= Scale; Left.G *= Scale; Left.B *= Scale;
	Right.R *= Scale; Right.G *= Scale; Right.B *= Scale;
	const auto Close = [](float A, float B)
	{
		const float Scale2 = (std::max)(1.0f, (std::max)(std::fabs(A), std::fabs(B)));
		return std::fabs(A - B) <= 0.02f * Scale2;
	};
	MAHO_TEST_CHECK_MSG(Context, Close(Left.R, Right.R) && Close(Left.G, Right.G)
		&& Close(Left.B, Right.B),
		"the image must stay continuous across the Froxel volume's far plane (no double fog)");
	MAHO_TEST_CHECK_MSG(Context, Left.R < 0.4f && Right.R < 0.4f,
		"the continuity image must actually carry the fog attenuation");
}

// ── 3) Off-switch equivalence and default semantics ────────────────────────────────────────────────

void OffSwitchAndDefaults(Test::FCaseContext& Context, FDevice& Device, FAtmosphereConfig& Config)
{
	// Pipeline / atmosphere defaults must not enable anything on an existing frame.
	FSceneViewBudget Budget{};
	MAHO_TEST_CHECK(Context, !Budget.SkyAtmosphere && !Budget.VolumetricFog);
	MAHO_TEST_CHECK(Context, Budget.VolumetricFogTemporal);
	MAHO_TEST_CHECK(Context, Budget.FroxelFog.bEnable);
	FSceneRequest Request{};
	MAHO_TEST_CHECK(Context, !Request.ResetVolumetricFogHistory);
	FAtmosphereFrameDesc DefaultFrame{};
	MAHO_TEST_CHECK(Context, !DefaultFrame.bEnableTemporalReprojection
		&& !DefaultFrame.bResetVolumetricFogHistory);
	FAtmosphereFogPassDesc DefaultFog{};
	MAHO_TEST_CHECK(Context, !DefaultFog.bCompositeSkyOnFarDepth && DefaultFog.bApplyAerialPerspective);
	FAtmosphereConfig DefaultConfig{};
	MAHO_TEST_CHECK(Context, DefaultConfig.Froxel.bEnable && DefaultConfig.AerialPerspective.bEnable);

	// Re-create the service with Froxel disabled and a zero-density analytic fog.
	Device.Atmosphere->Shutdown();
	Config.Froxel.bEnable = false;
	Config.AerialPerspective.bEnable = false;
	Config.Fog.BaseDensity = 0.0f;
	Config.Fog.HeightFalloff = 0.0f;
	Config.Fog.StartDistance = 0.0f;
	Config.Fog.InscatteringColor = FVec3{ 0.0f, 0.0f, 0.0f };
	Config.Fog.DirectionalInscatteringColor = FVec3{ 0.0f, 0.0f, 0.0f };
	Config.Params = MakeParams(30.0f * kDegToRad, 0.0f);
	MAHO_TEST_REQUIRE_MSG(Context, Device.Atmosphere->Initialize(Config),
		"the atmosphere service failed to re-initialize with the off switches");
	// RecordApplyFog always binds the SkyViewLut; the plugin's own bake is what transitions it to
	// ShaderRead, even though this frame composites no sky, applies no AP and integrates no Froxel.
	MAHO_TEST_REQUIRE_MSG(Context, Device.RunFrame([&](IRHICommandList& List)
	{
		return Device.Atmosphere->UpdatePrecomputedLuts(*Device.Rhi, List);
	}), "the off-switch LUT bake failed");

	constexpr std::uint32_t Width = 8u;
	constexpr std::uint32_t Height = 8u;
	FAtmosphereFrameDesc Frame = MakeCameraFrame(Width, Height, FVec3{ 0.0f, 0.0f, 0.0f },
		FVec3{ 0.0f, 0.0f, -100.0f }, 60.0f * kDegToRad, 0.5f, 1000.0f);
	Frame.SunDirection = FVec3{ 0.0f, 1.0f, 0.0f };
	Frame.SunIlluminance = FVec3{ 0.0f, 0.0f, 0.0f };
	Frame.Fog = Config.Fog;
	Frame.bEnableTemporalReprojection = false;
	const std::size_t Count = static_cast<std::size_t>(Width) * Height;
	std::vector<FVec3> Colors(Count);
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		const float V = 0.1f + 0.8f * static_cast<float>(Index % 5u) / 4.0f;
		Colors[Index] = FVec3{ V, 1.0f - V, 0.25f + 0.5f * V };
	}
	const std::vector<std::byte> Expected = MakeHdrBytes(Colors);
	std::vector<float> Depths(Count, ReverseZDepth(10.0f, Frame.NearZ, Frame.FarZ));
	std::vector<std::byte> Raw;
	MAHO_TEST_REQUIRE_MSG(Context, Device.ApplyFog(Frame, false, false, Colors, Depths, Raw),
		"the off-switch ApplyFog frame failed");
	MAHO_TEST_CHECK_MSG(Context, Raw == Expected,
		"with Froxel/AP/sky-composite off and zero fog density the output must be bit-identical to the input");
}

} // namespace

void AtmosphereSkyAndVolumetricFogDevice(::Maho::Test::FCaseContext& Context)
{
	FDevice Device;
	MAHO_TEST_REQUIRE_MSG(Context, Device.Start(Context), Device.Error);
	IAtmosphereService& Atmosphere = *Device.Atmosphere;

	FAtmosphereConfig Config;
	Config.Params = MakeParams(45.0f * kDegToRad, 20.0f);
	Config.Fog.BaseDensity = 0.02f;
	Config.Fog.HeightFalloff = 0.0f;
	Config.Fog.ReferenceHeight = 0.0f;
	Config.Fog.StartDistance = 0.0f;
	Config.Fog.MaxOpacity = 1.0f;
	Config.Fog.InscatteringColor = FVec3{ 0.0f, 0.0f, 0.0f };
	Config.Fog.DirectionalInscatteringColor = FVec3{ 0.0f, 0.0f, 0.0f };
	Config.Froxel.GridWidth = 32u;
	Config.Froxel.GridHeight = 18u;
	Config.Froxel.GridDepth = 32u;
	Config.Froxel.NearMeters = 1.0f;
	Config.Froxel.FarMeters = 100.0f;
	Config.Froxel.bEnable = true;
	MAHO_TEST_REQUIRE_MSG(Context, Atmosphere.Initialize(Config), "Atmosphere initialization failed");

	SkyAtmosphereLuts(Context, Device);
	FroxelVolumePhysics(Context, Device);
	FroxelTemporalReprojection(Context, Device);
	FroxelFarPlaneContinuity(Context, Device);
	OffSwitchAndDefaults(Context, Device, Config);

	Device.DisposeBuffer();
	if (Device.Atmosphere != nullptr)
	{
		Device.Atmosphere->Shutdown();
	}
	if (Device.Render != nullptr)
	{
		Device.Render->Shutdown();
	}
	MAHO_TEST_REQUIRE(Context, Device.Rhi != nullptr);
	MAHO_TEST_CHECK(Context, Device.Rhi->GetLiveResourceCount() == 0u);
	Device.Rhi->ShutdownDevice();
	MAHO_TEST_CHECK(Context, Device.Rhi->GetLastReclaimedLeakCount() == 0u);
	MAHO_TEST_CHECK(Context, Device.Rhi->GetValidationErrorCount() == 0u);
	MAHO_TEST_CHECK(Context, Device.Rhi->GetValidationWarningCount() == 0u);
}

MAHO_TEST_CASE("Atmosphere.SkyAndVolumetricFogDevice", AtmosphereSkyAndVolumetricFogDevice)
