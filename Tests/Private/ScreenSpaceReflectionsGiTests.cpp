/// Real-Vulkan contracts for the Wave 2A screen-space GI stack:
///   1. `GpuScene.IblShAndPrefilter` -- Atmosphere sky -> SH9 / GGX prefilter cube / split-sum BRDF LUT.
///   2. `GpuScene.SsrMirrorHitAndIblFallback` -- Reverse-Z Hi-Z mirror reflection, miss fallback and roughness fade.
///   3. `GpuScene.SsgiColorBleedBounce` -- single-bounce diffuse colour bleed and temporal stability.
///   4. `GpuScene.SsrSsgiDisabledEquivalence` -- the pipeline's default-off switches are byte identical.
#include "DirectLightingDevice.h"
#include "RenderAssetInputFixture.h"

#include <Atmosphere/IAtmosphere.h>
#include <GeometryBuilder/GeometryPages.h>
#include <GpuScene/IScreenSpaceReflections.h>
#include <GpuScene/ISurfaceMaterial.h>
#include <ProjectImporter/IProjectImporter.h>
#include <ProjectImporter/RenderGpuSceneWorld.h>
#include <ProjectImporter/RenderSceneDeployment.h>
#include <ProjectImporter/RenderSceneIndexBuilder.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <Runtime/EngineRuntime.h>
#include <Shader/IShaderProgramLibrary.h>
#include <ShaderRevision.generated.h>
#include <VFS/IVFS.h>

#include <Core/Module/Module.h>

#include "../../Projects/DefaultGame/App/MahoGamePlayer/Private/RenderScenePipeline.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace
{
using namespace Maho;
using namespace Maho::Test;
using namespace Maho::Test::PlayerProcess;

// ── binary16 helpers (the formats every IBL readback uses) ────────────────────────────────────────

[[nodiscard]] float HalfToFloat(std::uint16_t Half)
{
	const std::uint32_t Sign = static_cast<std::uint32_t>(Half & 0x8000u) << 16;
	const std::uint32_t Exponent = static_cast<std::uint32_t>((Half >> 10) & 0x1Fu);
	const std::uint32_t Mantissa = static_cast<std::uint32_t>(Half & 0x3FFu);
	if (Exponent == 0u)
	{
		if (Mantissa == 0u) return std::bit_cast<float>(Sign);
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

[[nodiscard]] bool Finite(float Value) { return std::isfinite(Value); }

[[nodiscard]] FVec3 Unit(FVec3 V)
{
	const float Len = std::sqrt(V.X * V.X + V.Y * V.Y + V.Z * V.Z);
	return Len > 0.0f ? FVec3{ V.X / Len, V.Y / Len, V.Z / Len } : FVec3{};
}

[[nodiscard]] float Luma(const FVec3& C)
{
	return 0.2126f * C.X + 0.7152f * C.Y + 0.0722f * C.Z;
}

// ── 1) Atmosphere IBL: SH9 / prefilter cube / split-sum BRDF LUT ─────────────────────────────────

[[nodiscard]] bool WaitForEpoch(IRHI& Rhi, std::uint64_t Epoch)
{
	if (Epoch == 0u) return false;
	const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
	do
	{
		if (!Rhi.PollFrameEpochs()) return false;
		if (Rhi.IsFrameEpochComplete(Epoch)) return true;
		std::this_thread::yield();
	} while (std::chrono::steady_clock::now() < Deadline);
	return false;
}

struct FIblDevice
{
	FEngineRuntime Runtime;
	IRHI* Rhi = nullptr;
	IRenderService* Render = nullptr;
	IAtmosphereService* Atmosphere = nullptr;
	FRHIBufferHandle Read{};
	std::uint32_t SlotCursor = 0;
	std::string Error;

	bool Start(Test::FCaseContext& Context)
	{
		FEngineConfig Config;
		Config.NumWorkers = 2;
		Config.FramesInFlight = 2;
		Config.StartupModules = { "Paths", "Config", "Log", "Platform", "ShaderProgram", "RHI",
			"Render", "Atmosphere" };
		if (!Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config)) return false;
		Rhi = GetRHI();
		Render = GetRenderService();
		Atmosphere = GetAtmosphere();
		auto* Pool = Runtime.GetWorkerPool();
		auto* Library = GetShaderProgramLibrary();
		if (Rhi == nullptr || Render == nullptr || Atmosphere == nullptr || Pool == nullptr ||
			Library == nullptr) return false;
		const auto ShaderPath = GetExecutableDirectory() / "ShaderLibrary.bin";
		if (!Library->LoadLibraryFromFile(WideToUtf8(ShaderPath.wstring()), KShaderRevision, &Error) ||
			!Rhi->InitializeForPlatform(2, Pool->GetParallelSlotCount()) || !Rhi->IsHeadless() ||
			!Render->Initialize(*Pool, 2)) return false;
		FRHIBufferDesc ReadDesc{};
		ReadDesc.SizeBytes = 1u << 20;
		ReadDesc.Usage = ERHIBufferUsage::TransferDst;
		ReadDesc.Memory = ERHIMemoryUsage::GpuToCpu;
		ReadDesc.DebugName = "SsrGiTest.Readback";
		Read = Rhi->CreateBuffer(ReadDesc);
		return Read.IsValid();
	}

	bool RunFrame(const std::function<bool(IRHICommandList&)>& Record)
	{
		const std::uint32_t Slot = SlotCursor % 2u;
		++SlotCursor;
		if (!Rhi->BeginFrameSlot(Slot)) return false;
		IRHICommandList* List = Rhi->AcquireCommandList(Slot, 0);
		if (List == nullptr) return false;
		List->Begin();
		const bool bRecorded = Record(*List);
		if (!bRecorded) List->FailRecording();
		List->End();
		if (!bRecorded || !List->IsRecordingValid()) return false;
		const FRHICommandListHandle Handle = List->GetHandle();
		FRHIFrameReceipt Receipt{};
		if (!Rhi->SubmitFrameAndPresent(Slot, std::span<const FRHICommandListHandle>(&Handle, 1), {},
			&Receipt)) return false;
		return WaitForEpoch(*Rhi, Receipt.Epoch);
	}

	bool ReadRaw(std::size_t Bytes, std::vector<std::byte>& Out)
	{
		if (Bytes > (1u << 20)) return false;
		Out.resize(Bytes);
		return Rhi->ReadbackBuffer(Read, std::span<std::byte>(Out.data(), Out.size()));
	}

	void Dispose()
	{
		if (Rhi != nullptr && Read.IsValid()) Rhi->DestroyBuffer(Read);
		Read = {};
	}
};

struct FHdrTexel { float R{}, G{}, B{}, A{}; };

struct FCubeImage
{
	std::uint32_t Size = 0;
	std::uint32_t Faces = 0;
	std::vector<FHdrTexel> Texels;

	[[nodiscard]] const FHdrTexel& At(std::uint32_t Face, std::uint32_t X, std::uint32_t Y) const
	{
		return Texels[(static_cast<std::size_t>(Face) * Size + Y) * Size + X];
	}
};

[[nodiscard]] FCubeImage DecodeCube(std::span<const std::byte> Bytes, std::uint32_t Size,
	std::uint32_t Faces = 6u)
{
	FCubeImage Image;
	Image.Size = Size;
	Image.Faces = Faces;
	const std::size_t Count = static_cast<std::size_t>(Faces) * Size * Size;
	Image.Texels.resize(Count);
	for (std::size_t Index = 0u; Index < Count; ++Index)
	{
		const std::byte* Pixel = Bytes.data() + Index * 8u;
		Image.Texels[Index] = FHdrTexel{ HalfToFloat(LoadHalf(Pixel)),
			HalfToFloat(LoadHalf(Pixel + 2u)), HalfToFloat(LoadHalf(Pixel + 4u)),
			HalfToFloat(LoadHalf(Pixel + 6u)) };
	}
	return Image;
}

[[nodiscard]] bool CubeFiniteNonNegative(const FCubeImage& Image)
{
	for (const auto& T : Image.Texels)
		if (!Finite(T.R) || !Finite(T.G) || !Finite(T.B) || !Finite(T.A) ||
			T.R < 0.0f || T.G < 0.0f || T.B < 0.0f) return false;
	return true;
}

[[nodiscard]] float CubeFaceLuminance(const FCubeImage& Image, std::uint32_t Face)
{
	double Sum = 0.0;
	for (std::uint32_t Y = 0u; Y < Image.Size; ++Y)
		for (std::uint32_t X = 0u; X < Image.Size; ++X)
			Sum += Luma(FVec3{ Image.At(Face, X, Y).R, Image.At(Face, X, Y).G, Image.At(Face, X, Y).B });
	return static_cast<float>(Sum / (double(Image.Size) * double(Image.Size)));
}

/// Mean per-face spatial variance of luminance. A rougher mip must be strictly smoother.
[[nodiscard]] double CubeFaceVariance(const FCubeImage& Image)
{
	double Total = 0.0;
	for (std::uint32_t Face = 0u; Face < Image.Faces; ++Face)
	{
		double Sum = 0.0, Sum2 = 0.0;
		const double Count = double(Image.Size) * double(Image.Size);
		for (std::uint32_t Y = 0u; Y < Image.Size; ++Y)
			for (std::uint32_t X = 0u; X < Image.Size; ++X)
			{
				const double L = Luma(FVec3{ Image.At(Face, X, Y).R, Image.At(Face, X, Y).G,
					Image.At(Face, X, Y).B });
				Sum += L;
				Sum2 += L * L;
			}
		const double Mean = Sum / Count;
		Total += std::max(Sum2 / Count - Mean * Mean, 0.0);
	}
	return Total / double(Image.Faces);
}

/// The exact GLSL `ssrSkyShDiffuse` (`ReflectionEnvironmentShared.ush:84-103`).
[[nodiscard]] FVec3 SkyShDiffuse(const std::array<float, 32>& Sh, const FVec3& Normal)
{
	const auto Dot4 = [&](std::size_t Row, float X, float Y, float Z, float W)
	{
		return Sh[Row * 4 + 0] * X + Sh[Row * 4 + 1] * Y + Sh[Row * 4 + 2] * Z + Sh[Row * 4 + 3] * W;
	};
	const float X = Normal.X, Y = Normal.Y, Z = Normal.Z;
	FVec3 I0{ Dot4(0, X, Y, Z, 1.0f), Dot4(1, X, Y, Z, 1.0f), Dot4(2, X, Y, Z, 1.0f) };
	const float VX = X * Y, VY = Y * Y, VZ = Y * Z, VW = Z * X;
	FVec3 I1{ Dot4(3, VX, VY, VZ, VW), Dot4(4, VX, VY, VZ, VW), Dot4(5, VX, VY, VZ, VW) };
	const float Vc = X * X - Y * Y;
	FVec3 I2{ Sh[24] * Vc, Sh[25] * Vc, Sh[26] * Vc };
	const auto Clean = [](float V){ return Finite(V) ? (std::max)(V, 0.0f) : 0.0f; };
	return FVec3{ Clean(I0.X + I1.X + I2.X), Clean(I0.Y + I1.Y + I2.Y), Clean(I0.Z + I1.Z + I2.Z) };
}

struct FIblReadback
{
	std::array<float, 32> Sh{};
	FCubeImage CubeMip0, CubeMip4;
	std::vector<std::uint16_t> BrdfHalf;
};

void IblShAndPrefilter(Test::FCaseContext& Context)
{
	FIblDevice Device;
	MAHO_TEST_REQUIRE_MSG(Context, Device.Start(Context), Device.Error);

	FAtmosphereParams Params;
	Params.SunDirection = Unit(FVec3{ 0.3f, 0.7f, 0.5f });
	FAtmosphereConfig Config;
	Config.Params = Params;
	Config.Ibl.bEnable = true;
	Config.Ibl.SpecularCubeSize = 64;
	// A dark lower hemisphere isolates the sky's angular energy. The physical
	// default is the planet's own sunlit ground bounce, which can outshine the
	// zenith; the IBL config's explicit override is the contract for a dark
	// lower hemisphere.
	Config.Ibl.bLowerHemisphereSolid = true;
	Config.Ibl.LowerHemisphereColor = { 0.0f, 0.0f, 0.0f };
	MAHO_TEST_REQUIRE_MSG(Context, Device.Atmosphere->Initialize(Config), "Atmosphere initialization failed");
	MAHO_TEST_CHECK(Context, Device.Atmosphere->GetIblStats().CubeSize == 64u &&
		Device.Atmosphere->GetIblStats().MipCount == 7u &&
		Device.Atmosphere->GetSpecularPrefilterMipCount() == 7u);

	constexpr std::uint64_t OffSh = 0u;
	constexpr std::uint64_t Cube0Bytes = 64ull * 64ull * 6ull * 8ull;
	constexpr std::uint64_t Cube4Bytes = 4ull * 4ull * 6ull * 8ull;
	constexpr std::uint64_t OffCube0 = OffSh + 128u;
	constexpr std::uint64_t OffCube4 = OffCube0 + Cube0Bytes;
	constexpr std::uint64_t OffLut = OffCube4 + Cube4Bytes;
	constexpr std::uint64_t LutBytes = 128ull * 32ull * 4ull;
	constexpr std::uint64_t TotalBytes = OffLut + LutBytes;

	const auto RecordFirst = [&](IRHICommandList& List)
	{
		IAtmosphereService& A = *Device.Atmosphere;
		if (!A.UpdatePrecomputedLuts(*Device.Rhi, List) || !A.UpdateSkyIbl(*Device.Rhi, List)) return false;
		const auto Sh = A.GetSkyIrradianceShBuffer();
		const auto Cube = A.GetSpecularPrefilterCubemap();
		const auto Lut = A.GetBrdfLut();
		if (!Sh.IsValid() || !Cube.IsValid() || !Lut.IsValid() || !A.GetIblStats().bShValid ||
			!A.GetIblStats().bBrdfLutUploaded) return false;
		List.BufferBarrier(Sh, ERHIBufferState::ShaderRead, ERHIBufferState::TransferSrc);
		List.CopyBuffer(Sh, Device.Read, 128u, 0u, OffSh);
		List.BufferBarrier(Sh, ERHIBufferState::TransferSrc, ERHIBufferState::ShaderRead);
		List.TransitionTexture(Cube, ERHITextureState::ShaderRead, ERHITextureState::TransferSrc);
		FRHITextureCopyRegion R0{};
		R0.MipLevel = 0u; R0.BaseArrayLayer = 0u; R0.LayerCount = 6u; R0.Extent = { 0, 0, 0 };
		List.CopyTextureToBuffer(Cube, Device.Read, R0, OffCube0);
		FRHITextureCopyRegion R4{};
		R4.MipLevel = 4u; R4.BaseArrayLayer = 0u; R4.LayerCount = 6u; R4.Extent = { 0, 0, 0 };
		List.CopyTextureToBuffer(Cube, Device.Read, R4, OffCube4);
		List.TransitionTexture(Cube, ERHITextureState::TransferSrc, ERHITextureState::ShaderRead);
		List.TransitionTexture(Lut, ERHITextureState::ShaderRead, ERHITextureState::TransferSrc);
		List.CopyTextureToBuffer(Lut, Device.Read, FRHITextureCopyRegion{}, OffLut);
		List.TransitionTexture(Lut, ERHITextureState::TransferSrc, ERHITextureState::ShaderRead);
		return true;
	};
	MAHO_TEST_REQUIRE_MSG(Context, Device.RunFrame(RecordFirst), "IBL bake/readback frame failed");

	std::vector<std::byte> Raw;
	MAHO_TEST_REQUIRE_MSG(Context, Device.ReadRaw(TotalBytes, Raw), "IBL readback failed");
	std::array<float, 32> HighSh{};
	{
		FIblReadback Out;
		for (std::uint32_t I = 0u; I < 32u; ++I)
		{
			float V = 0.0f;
			std::memcpy(&V, Raw.data() + OffSh + I * 4u, 4u);
			Out.Sh[I] = V;
		}
		Out.CubeMip0 = DecodeCube(std::span<const std::byte>(Raw.data() + OffCube0, Cube0Bytes), 64u);
		Out.CubeMip4 = DecodeCube(std::span<const std::byte>(Raw.data() + OffCube4, Cube4Bytes), 4u);
		Out.BrdfHalf.resize(static_cast<std::size_t>(LutBytes / 2u));
		std::memcpy(Out.BrdfHalf.data(), Raw.data() + OffLut, LutBytes);
		HighSh = Out.Sh;

		// a) SH9 SSBO
		bool ShFinite = true;
		for (const float V : Out.Sh) ShFinite = ShFinite && Finite(V);
		MAHO_TEST_CHECK(Context, ShFinite);
		MAHO_TEST_CHECK(Context, Out.Sh[31] == 1.0f);
		MAHO_TEST_CHECK(Context, Out.Sh[28] > 0.0f && Out.Sh[29] > 0.0f && Out.Sh[30] > 0.0f);
		const FVec3 Zenith = SkyShDiffuse(Out.Sh, FVec3{ 0.0f, 1.0f, 0.0f });
		const FVec3 Nadir = SkyShDiffuse(Out.Sh, FVec3{ 0.0f, -1.0f, 0.0f });
		const FVec3 SideX = SkyShDiffuse(Out.Sh, FVec3{ 1.0f, 0.0f, 0.0f });
		const FVec3 MinusX = SkyShDiffuse(Out.Sh, FVec3{ -1.0f, 0.0f, 0.0f });
		const FVec3 SideZ = SkyShDiffuse(Out.Sh, FVec3{ 0.0f, 0.0f, 1.0f });
		const FVec3 MinusZ = SkyShDiffuse(Out.Sh, FVec3{ 0.0f, 0.0f, -1.0f });
		MAHO_TEST_CHECK_MSG(Context, Luma(Zenith) > 0.0f && Luma(Zenith) > Luma(Nadir),
			std::format("zenith={} nadir={}", Luma(Zenith), Luma(Nadir)));
		for (const FVec3& V : { Zenith, Nadir, SideX, MinusX, SideZ, MinusZ })
			MAHO_TEST_CHECK(Context, Finite(V.X) && Finite(V.Y) && Finite(V.Z) &&
				V.X >= 0.0f && V.Y >= 0.0f && V.Z >= 0.0f);

		// b) GGX prefilter cube: mip 0 vs the fully rough mip 4.
		MAHO_TEST_CHECK(Context, CubeFiniteNonNegative(Out.CubeMip0));
		MAHO_TEST_CHECK(Context, CubeFiniteNonNegative(Out.CubeMip4));
		MAHO_TEST_CHECK(Context, CubeFaceLuminance(Out.CubeMip0, 2u) > 0.0f);
		MAHO_TEST_CHECK_MSG(Context, CubeFaceLuminance(Out.CubeMip0, 2u) >
			CubeFaceLuminance(Out.CubeMip0, 3u),
			std::format("+Y={} -Y={}", CubeFaceLuminance(Out.CubeMip0, 2u),
				CubeFaceLuminance(Out.CubeMip0, 3u)));
		MAHO_TEST_CHECK_MSG(Context, CubeFaceVariance(Out.CubeMip4) < CubeFaceVariance(Out.CubeMip0),
			std::format("mip4 var={} mip0 var={}", CubeFaceVariance(Out.CubeMip4),
				CubeFaceVariance(Out.CubeMip0)));

		// c) Split-sum BRDF LUT (128x32, R16G16_SFloat, x = NoV, y = Roughness).
		const auto At = [&](std::uint32_t X, std::uint32_t Y)
		{
			return std::pair<float, float>{ HalfToFloat(Out.BrdfHalf[(static_cast<std::size_t>(Y) * 128u + X) * 2u]),
				HalfToFloat(Out.BrdfHalf[(static_cast<std::size_t>(Y) * 128u + X) * 2u + 1u]) };
		};
		bool LutFinite = true, LutRange = true, LutEnergy = true;
		for (std::uint32_t Y = 0u; Y < 32u; ++Y)
			for (std::uint32_t X = 0u; X < 128u; ++X)
			{
				const auto [A, B] = At(X, Y);
				LutFinite = LutFinite && Finite(A) && Finite(B);
				LutRange = LutRange && A >= 0.0f && B >= 0.0f;
				LutEnergy = LutEnergy && A + B <= 1.05f;
			}
		MAHO_TEST_CHECK(Context, LutFinite && LutRange);
		MAHO_TEST_CHECK_MSG(Context, LutEnergy, "BRDF LUT must conserve energy (A + B <= 1.05)");
		{
			const auto [A, B] = At(64u, 16u);
			MAHO_TEST_CHECK_MSG(Context, A > 0.0f && B > 0.0f && A + B > 0.1f,
				std::format("mid A={} B={}", A, B));
		}
		{
			const auto [A, B] = At(0u, 1u);
			MAHO_TEST_CHECK_MSG(Context, B > A, std::format("grazing A={} B={}", A, B));
		}
		{
			const auto [A, B] = At(127u, 1u);
			MAHO_TEST_CHECK_MSG(Context, A > 0.8f && B < 0.1f, std::format("normal A={} B={}", A, B));
		}
	}

	// A lower sun must change the SH energy and keep the physical directionality.
	{
		FAtmosphereParams Low = Params;
		Low.SunDirection = Unit(FVec3{ 0.8f, 0.05f, 0.6f });
		Device.Atmosphere->SetParams(Low);
		const auto RecordLow = [&](IRHICommandList& List)
		{
			IAtmosphereService& A = *Device.Atmosphere;
			if (!A.UpdatePrecomputedLuts(*Device.Rhi, List) || !A.UpdateSkyIbl(*Device.Rhi, List)) return false;
			const auto Sh = A.GetSkyIrradianceShBuffer();
			if (!Sh.IsValid()) return false;
			List.BufferBarrier(Sh, ERHIBufferState::ShaderRead, ERHIBufferState::TransferSrc);
			List.CopyBuffer(Sh, Device.Read, 128u, 0u, 0u);
			List.BufferBarrier(Sh, ERHIBufferState::TransferSrc, ERHIBufferState::ShaderRead);
			return true;
		};
		MAHO_TEST_REQUIRE_MSG(Context, Device.RunFrame(RecordLow), "low-sun IBL frame failed");
		MAHO_TEST_REQUIRE_MSG(Context, Device.ReadRaw(128u, Raw), "low-sun SH readback failed");
		std::array<float, 32> LowSh{};
		for (std::uint32_t I = 0u; I < 32u; ++I)
			std::memcpy(&LowSh[I], Raw.data() + I * 4u, 4u);
		const FVec3 LowZenith = SkyShDiffuse(LowSh, FVec3{ 0.0f, 1.0f, 0.0f });
		const FVec3 LowNadir = SkyShDiffuse(LowSh, FVec3{ 0.0f, -1.0f, 0.0f });
		const FVec3 HighZenith = SkyShDiffuse(HighSh, FVec3{ 0.0f, 1.0f, 0.0f });
		MAHO_TEST_CHECK_MSG(Context, Luma(LowZenith) > Luma(LowNadir),
			std::format("low zenith={} nadir={}", Luma(LowZenith), Luma(LowNadir)));
		double Diff = 0.0;
		for (std::uint32_t I = 0u; I < 28u; ++I)
			Diff = (std::max)(Diff, std::abs(double(LowSh[I]) - double(HighSh[I])) /
				(1.0 + std::abs(double(HighSh[I]))));
		MAHO_TEST_CHECK_MSG(Context, Diff > 1.0e-3,
			std::format("the sun elevation did not change the SH coefficients (diff={})", Diff));
		MAHO_TEST_CHECK_MSG(Context, Luma(LowZenith) < Luma(HighZenith),
			std::format("low-sun zenith={} high-sun zenith={}", Luma(LowZenith), Luma(HighZenith)));
		const double LowAvg = 0.2126 * LowSh[28] + 0.7152 * LowSh[29] + 0.0722 * LowSh[30];
		const double HighAvg = 0.2126 * HighSh[28] + 0.7152 * HighSh[29] + 0.0722 * HighSh[30];
		MAHO_TEST_CHECK_MSG(Context, LowAvg < HighAvg,
			std::format("low-sun average={} high-sun average={}", LowAvg, HighAvg));
		// Keep the low-sun directional energy alive as well.
		MAHO_TEST_CHECK(Context, LowSh[28] > 0.0f && LowSh[29] > 0.0f && LowSh[30] > 0.0f);
	}

	Device.Dispose();
	Device.Atmosphere->Shutdown();
	Device.Render->Shutdown();
	MAHO_TEST_REQUIRE(Context, Device.Rhi != nullptr);
	MAHO_TEST_CHECK(Context, Device.Rhi->GetLiveResourceCount() == 0u);
	Device.Rhi->ShutdownDevice();
	MAHO_TEST_CHECK(Context, Device.Rhi->GetLastReclaimedLeakCount() == 0u);
	MAHO_TEST_CHECK(Context, Device.Rhi->GetValidationErrorCount() == 0u);
	MAHO_TEST_CHECK(Context, Device.Rhi->GetValidationWarningCount() == 0u);
}

// ── Shared real GpuScene fixture for SSR / SSGI ──────────────────────────────────────────────────

using namespace Maho::Test::DirectDevice;
using namespace Maho::Test::RasterSheet;

[[nodiscard]] FView StageView()
{
	// 17 x 17 matches the fixed DirectDevice view extents the fixture plans for.
	// A nearly horizontal, slightly downward camera sees the face-on wall at
	// z = -2.5 and the floor at its foot. The shallow tilt keeps the wall's
	// screen-space depth nearly constant (the Furthest HZB's conservative test
	// can still resolve it) while the floor remains visible below the wall.
	return FView{ 91, 0, { 0.0f, 0.75f, 2.0f }, { 0.0f, 0.5f, -2.5f }, KPi / 3.0f, 0.5f, 10.0f, 17, 17, 0 };
}

[[nodiscard]] FChange FloorChange()
{
	FChange C;
	C.EntityIndex = 1;
	C.EntityGeneration = 7;
	C.Instance = 0;
	C.BindingSet = Opaque;
	C.Position = { 0.0f, 0.0f, -0.25f };
	C.RotationEuler = { -KPi * 0.5f, 0.0f, 0.0f };
	C.Scale = { 3.0f, 3.0f, 1.0f };
	return C;
}

[[nodiscard]] FChange WallChange()
{
	FChange C;
	C.EntityIndex = 2;
	C.EntityGeneration = 7;
	C.Instance = 1;
	C.BindingSet = Opaque;
	C.Position = { 0.0f, 1.0f, -2.5f };
	C.Scale = { 1.0f, 1.0f, 1.0f };
	return C;
}

[[nodiscard]] FVec3 SurfaceNormalAt(const FSurfaceResult& S, U32 Index)
{
	const U32* P = S.Pixels.data() + 8ull * Index;
	FVec3 N{ std::bit_cast<float>(P[3]), std::bit_cast<float>(P[4]), std::bit_cast<float>(P[5]) };
	if ((P[6] & 2u) == 0u) N = { -N.X, -N.Y, -N.Z };
	return Unit(N);
}

[[nodiscard]] FVec3 SurfaceWorldPositionAt(const FSurfaceResult& S, const FView& V, U32 Index)
{
	const U32* P = S.Pixels.data() + 8ull * Index;
	return FVec3{ std::bit_cast<float>(P[0]) + V.Position.X,
		std::bit_cast<float>(P[1]) + V.Position.Y, std::bit_cast<float>(P[2]) + V.Position.Z };
}

[[nodiscard]] FVec3 ReflectRay(const FVec3& View, const FVec3& N)
{
	// GLSL reflect(-V, N): I = -V.
	const FVec3 I{ -View.X, -View.Y, -View.Z };
	const float D = I.X * N.X + I.Y * N.Y + I.Z * N.Z;
	return Unit(FVec3{ I.X - 2.0f * D * N.X, I.Y - 2.0f * D * N.Y, I.Z - 2.0f * D * N.Z });
}

/// ELazarov's `EnvBRDFApprox` exactly as `ssrEnvBRDFApprox` evaluates it.
[[nodiscard]] float EnvBrdfApprox(float Roughness, float NoV)
{
	const float C0x = -1.0f * Roughness + 1.0f, C0y = -0.0275f * Roughness + 0.0425f;
	const float C0z = -0.572f * Roughness + 1.04f, C0w = 0.022f * Roughness - 0.04f;
	const float A004 = (std::min)(C0x * C0x, std::exp2(-9.28f * NoV)) * C0x + C0y;
	const float Ab = (-1.04f) * A004 + C0z;
	const float Bb = 1.04f * A004 + C0w;
	return 0.04f * Ab + 1.0f * Bb;
}

struct FReflectionDevice final
{
	FDevice Device;
	std::unique_ptr<IScreenSpaceReflections> Reflection;
	FScreenSpaceReflectionsFrame ReflectFrame;
	FScreenSpaceReflectionsResult ReflectResult;
	FScreenSpaceReflectionsDesc Desc;
	IAtmosphereService* Atmosphere = nullptr;
	U32 FrameIndex{};
	FView PreviousCamera{};
	bool HasPreviousCamera{};
	bool WithAtmosphereIbl{};
	bool UsePackedMaterial{};
	FRHIBufferHandle MaterialBuffer{};
	FRHIBufferDesc MaterialDesc{};

	bool Begin(Test::FCaseContext& Context, const FScreenSpaceReflectionsDesc& InDesc, bool UseAtmosphere,
		bool PackedMaterial = false)
	{
		WithAtmosphereIbl = UseAtmosphere;
		UsePackedMaterial = PackedMaterial;
		Desc = InDesc;
		if (!Device.Enable(Context, 8, DirectDevice::Sheet(), false, 2)) return false;
		if (UseAtmosphere)
		{
			const std::string_view Batch[] = { "Atmosphere" };
			if (!Device.Runtime.GetModules().InstallBatch(Batch)) return false;
			Atmosphere = GetAtmosphere();
			if (Atmosphere == nullptr) return false;
			FAtmosphereConfig Config;
			Config.Ibl.bEnable = true;
			Config.Ibl.SpecularCubeSize = 64;
			if (!Atmosphere->Initialize(Config)) return false;
			// The Atmosphere module's one-time initialization uploads its
			// fallback textures with the blocking one-shot API. Re-baseline the
			// steady-state counters AFTER it so the frame loop is still graded.
			Device.Waits = Device.Rhi->GetWaitIdleCount();
			Device.Writes = Device.Rhi->GetBlockingUploadCount();
			Device.Reads = Device.Rhi->GetReadbackCount();
			Desc.Ibl.SkyShBuffer = Atmosphere->GetSkyIrradianceShBuffer();
			Desc.Ibl.SpecularCubemap = Atmosphere->GetSpecularPrefilterCubemap();
			Desc.Ibl.BrdfLut = Atmosphere->GetBrdfLut();
			Desc.Ibl.SpecularMipCount = Atmosphere->GetSpecularPrefilterMipCount();
			Desc.Ibl.Intensity = 1.0f;
		}
		if (UsePackedMaterial)
		{
			// A synthetic Wave 2M compact Material GBuffer: red metal, roughness
			// 5/255, covered. The values are intentionally far from the FSsr
			// defaults so the decode path is observable in the SSR result.
			const U32 Pixels = Eye.Width*Eye.Height;
			MaterialDesc = FRHIBufferDesc{4ull*Pixels*KMaterialGBufferWords,
				ERHIBufferUsage::Storage|ERHIBufferUsage::TransferDst, ERHIMemoryUsage::CpuToGpu,
				"PbrReflection.Material"};
			MaterialBuffer = Device.Rhi->CreateBuffer(MaterialDesc);
			if (!MaterialBuffer.IsValid()) return false;
			std::vector<U32> Words(8ull*Pixels);
			for (U32 I = 0u; I < Pixels; ++I)
			{
				U32* W = Words.data()+8ull*I;
				// packUnorm4x8(LinearToSrgb(BaseColor.rgb), AO = 1)
				W[0] = 255u|(0u<<8)|(0u<<16)|(255u<<24);
				// packUnorm4x8(Metallic = 1, Specular = 0.5, Roughness = 5/255,
				// ShadingModelType = 0)
				W[1] = 255u|(128u<<8)|(5u<<16)|(0u<<24);
				W[7] = 1u; // MAT_GBUFFER_FLAG_COVERED
			}
			if (!Device.Rhi->UploadBuffer(MaterialBuffer,
					std::as_bytes(std::span<const U32>(Words)))) return false;
			// Re-baseline the one-time upload so the frame loop stays graded.
			Device.Waits = Device.Rhi->GetWaitIdleCount();
			Device.Writes = Device.Rhi->GetBlockingUploadCount();
			Device.Reads = Device.Rhi->GetReadbackCount();
			++Device.ConsumerPlan.Buffers;
		}
		auto* Gpu = GetService<IGpuScene>();
		Reflection = Gpu->CreateScreenSpaceReflections();
		if (!Reflection || !Reflection->Initialize(Device.MaxPixels, true, Device.Error)) return false;
		const auto Plan = ScreenSpaceReflectionsPlan(Desc);
		Device.ConsumerPlan.Buffers += Plan.Buffers;
		Device.ConsumerPlan.Textures += Plan.Textures;
		Device.ConsumerPlan.Passes += Plan.Passes;
		if (UseAtmosphere) ++Device.ConsumerPlan.Passes;
		auto Base = std::move(Device.AfterDepth);
		Device.AfterDepth = [this, Base = std::move(Base), UseAtmosphere](IRDGBuilder& G,
			std::size_t Slot, FView View, FDepthFrame D, bool Inspect) mutable
		{
			if (!Base(G, Slot, View, D, Inspect)) return false;
			if (UseAtmosphere)
			{
				if (Atmosphere == nullptr) return false;
				Atmosphere->TrackFrame(G, Slot);
				IRHI* const Hardware = Device.Rhi;
				IAtmosphereService* const Service = Atmosphere;
				if (!G.AddPass("Atmosphere.Ibl", [Hardware, Service](IRDGPassBuilder&) -> FRDGExecuteFn
					{
						return [Hardware, Service](const FRDGPassContext& C)
						{
							if (!Service->UpdatePrecomputedLuts(*Hardware, C.CommandList) ||
								!Service->UpdateSkyIbl(*Hardware, C.CommandList))
								C.CommandList.FailRecording();
						};
					}).IsValid()) return false;
			}
			FScreenSpaceReflectionsDesc Current = Desc;
			if (UsePackedMaterial)
			{
				const auto Imported = G.ImportExternalBuffer("PbrReflection.Material",MaterialBuffer,
					MaterialDesc,ERHIBufferState::ShaderRead);
				if (!Imported.IsValid()) return false;
				Current.Material.MaterialBuffer = Imported;
				Current.Material.MaterialBufferValid = true;
				Current.Material.PackedMaterialGBuffer = true;
			}
			Current.Ssr.FrameIndex = FrameIndex;
			Current.Ssgi.FrameIndex = FrameIndex;
			FView Previous{};
			if (HasPreviousCamera) Previous = PreviousCamera;
			return Reflection->Record(G, Slot, View, Previous, HasPreviousCamera, D, Device.Work.Surface,
				Device.Work.Direct.Pixels, Current, Inspect, ReflectFrame, Device.Error);
		};
		return true;
	}

	bool RunStage(const FBatch& Batch, const FView& View)
	{
		if (!Device.Run(Batch, View)) return false;
		ReflectResult = {};
		return Reflection->Ready(ReflectFrame) && Reflection->Matches(ReflectFrame, Device.Receipt) &&
			Reflection->Consume(ReflectFrame, ReflectResult, Device.Error);
	}

	void CloseStage(Test::FCaseContext& Context)
	{
		MAHO_TEST_CHECK(Context, !Reflection || Reflection->Close());
		Reflection.reset();
		if (MaterialBuffer.IsValid() && Device.Rhi != nullptr) Device.Rhi->DestroyBuffer(MaterialBuffer);
		MaterialBuffer = {};
		if (Atmosphere != nullptr) Atmosphere->Shutdown();
		Atmosphere = nullptr;
		Device.Close(Context);
	}
};

// ── 2) SSR mirror hit + IBL fallback ─────────────────────────────────────────────────────────────

[[nodiscard]] FLight StageSun(FVec3 DirectionToLight, FVec3 Color, float Intensity)
{
	auto L = DirectDevice::Lamp(0);
	L.Direction = { -DirectionToLight.X, -DirectionToLight.Y, -DirectionToLight.Z };
	L.Color = Color;
	L.Intensity = Intensity;
	L.CastShadow = false;
	return L;
}

enum class EReflectionExpectation { Ambiguous, Hit, Miss };

/// Classify a floor pixel by the analytic world-space reflection ray:
///   * Hit  -- the mirror ray hits the z = -2.5 wall well inside its bounds and
///             well within the kernel's world-space ray length (the surface's
///             linear view depth, UE's WorldTMax);
///   * Miss -- the ray lands outside the wall, or reaches it beyond that
///             length, so the kernel must fall back to IBL;
///   * Ambiguous -- within the margin around either boundary; not graded.
[[nodiscard]] EReflectionExpectation ClassifyFloorReflection(const FVec3& WorldPos,
	const FVec3& Normal, const FVec3& Reflection, const FVec3& CamRel, float Thickness,
	const FVec3& Forward)
{
	if (!(Reflection.Z < -1.0e-5f)) return EReflectionExpectation::Miss;
	const float T = (-2.5f - WorldPos.Z) / Reflection.Z;
	if (!(T > 0.0f)) return EReflectionExpectation::Miss;
	const float X = WorldPos.X + Reflection.X * T;
	const float Y = WorldPos.Y + Reflection.Y * T;
	const float Depth = CamRel.X * Forward.X + CamRel.Y * Forward.Y + CamRel.Z * Forward.Z;
	// The kernel starts the ray at the surface plus `N * Thickness`, so the
	// distance from the biased origin to the wall is shorter by that offset.
	const float Biased = T - Thickness * (Normal.X * Reflection.X + Normal.Y * Reflection.Y +
		Normal.Z * Reflection.Z);
	if (std::abs(X) <= 0.85f && Y >= 0.10f && Y <= 1.90f)
	{
		if (Biased <= 0.95f * Depth) return EReflectionExpectation::Hit;
		if (Biased >= 1.05f * Depth) return EReflectionExpectation::Miss;
		return EReflectionExpectation::Ambiguous;
	}
	if (std::abs(X) >= 1.25f || Y >= 2.35f) return EReflectionExpectation::Miss;
	if (Biased >= 1.05f * Depth) return EReflectionExpectation::Miss;
	return EReflectionExpectation::Ambiguous;
}

void SsrMirrorHitAndIblFallback(Test::FCaseContext& Context)
{
	const FView View = StageView();
	const FScreenSpaceReflectionsDesc Probe = [] {
		FScreenSpaceReflectionsDesc D;
		D.Ssr.Enabled = true;
		D.Ssr.NumRays = 4;
		D.Ssr.NumSteps = 16;
		D.Ssr.MaxRoughness = 0.7f;
		D.Ssr.Intensity = 1.0f;
		// 17 x 17 fixture: one world-space pixel footprint is ~0.4 m at the
		// wall, so the 0.05 m default normal bias is sub-pixel and the
		// surface would self-intersect inside its own pixel. Scale the
		// world-space thickness to the fixture resolution.
		D.Ssr.Thickness = 0.5f;
		D.Ssr.TemporalFilter = false;
		D.Material.DefaultRoughness = 0.02f;
		D.Material.DefaultMetallic = 0.0f;
		D.Material.DefaultSpecular = 0.5f;
		D.Ibl.Intensity = 1.0f;
		D.Ibl.AnalyticSky.Present = true;
		D.Ibl.AnalyticSky.Color = { 0.08f, 0.16f, 0.80f };
		D.Ibl.AnalyticSky.Lower = { 0.01f, 0.01f, 0.02f };
		D.Ibl.AnalyticSky.Intensity = 1.0f;
		return D;
	}();

	const FBatch Batch{ Session, true, { FloorChange(), WallChange() } };
	{
	FReflectionDevice F;
	F.Device.Sources = { StageSun(Unit(FVec3{ 0.0f, 0.0f, 1.0f }), FVec3{ 1.0f, 0.30f, 0.10f }, 8.0f) };
	MAHO_TEST_REQUIRE_MSG(Context, F.Begin(Context, Probe, false), F.Device.Error);
	MAHO_TEST_REQUIRE(Context, F.Device.Surface.Pixels.empty()); // not yet run
	MAHO_TEST_REQUIRE_MSG(Context, F.RunStage(Batch, View), F.Device.Error);
	MAHO_TEST_REQUIRE(Context, !F.ReflectResult.Fault &&
		F.ReflectResult.SsrPixels.size() == 4ull * 17u * 17u && F.ReflectResult.SsgiPixels.empty());
	MAHO_TEST_CHECK(Context, F.ReflectResult.SsrHits > 0u);

	U32 WallPixels = 0, SkyPixels = 0, WallCovered = 0;
	double WallR = 0.0, WallB = 0.0, SkyIblError = 0.0;
	const FVec3 Forward = Unit(FVec3{ View.Target.X - View.Position.X,
		View.Target.Y - View.Position.Y, View.Target.Z - View.Position.Z });
	const auto ExpectedIbl = [](const FVec3& N, const FVec3& V, float Roughness)
	{
		const FVec3 R = ReflectRay(V, N);
		const float NoV = std::clamp(N.X * V.X + N.Y * V.Y + N.Z * V.Z, 1.0e-4f, 1.0f);
		const FVec3 Radiance = R.Y >= 0.0f ? FVec3{ 0.08f, 0.16f, 0.80f }
			: FVec3{ 0.01f, 0.01f, 0.02f };
		const float E = EnvBrdfApprox(Roughness, NoV);
		return FVec3{ Radiance.X * E, Radiance.Y * E, Radiance.Z * E };
	};
	for (U32 I = 0; I < 17u * 17u; ++I)
	{
		const U32* P = F.Device.Surface.Pixels.data() + 8ull * I;
		if ((P[6] & 1u) == 0u) continue;
		const FVec3 N = SurfaceNormalAt(F.Device.Surface, I);
		if (N.Y < 0.9f) continue; // floor only
		const FVec3 Pos = SurfaceWorldPositionAt(F.Device.Surface, View, I);
		const FVec3 CamRel{ std::bit_cast<float>(P[0]), std::bit_cast<float>(P[1]),
			std::bit_cast<float>(P[2]) };
		const FVec3 V = Unit(FVec3{ View.Position.X - Pos.X, View.Position.Y - Pos.Y,
			View.Position.Z - Pos.Z });
		const FVec3 R = ReflectRay(V, N);
		const U32* Out = F.ReflectResult.SsrPixels.data() + 4ull * I;
		const float Cov = std::bit_cast<float>(Out[3]);
		const auto Class = ClassifyFloorReflection(Pos, N, R, CamRel, Probe.Ssr.Thickness, Forward);
		if (Class == EReflectionExpectation::Hit)
		{
			++WallPixels;
			if (Cov > 0.5f)
			{
				++WallCovered;
				WallR += std::bit_cast<float>(Out[0]);
				WallB += std::bit_cast<float>(Out[2]);
			}
			else
			{
				MAHO_TEST_CHECK_MSG(Context, false,
					std::format("wall-reflection pixel {} has coverage {}", I, Cov));
			}
		}
		else if (Class == EReflectionExpectation::Miss)
		{
			++SkyPixels;
			MAHO_TEST_CHECK_MSG(Context, Cov == 0.0f,
				std::format("sky-miss pixel {} has coverage {}", I, Cov));
			const FVec3 Expected = ExpectedIbl(N, V, 0.02f);
			for (int C = 0; C < 3; ++C)
			{
				const double Got = std::bit_cast<float>(Out[C]);
				const double Exp = C == 0 ? Expected.X : (C == 1 ? Expected.Y : Expected.Z);
				SkyIblError = (std::max)(SkyIblError, std::abs(Got - Exp) / (1.0 + std::abs(Exp)));
			}
		}
	}
	MAHO_TEST_CHECK_MSG(Context, WallPixels > 0 && SkyPixels > 0,
		std::format("wallPixels={} skyPixels={}", WallPixels, SkyPixels));
	MAHO_TEST_CHECK_MSG(Context, WallCovered == WallPixels && WallCovered > 0,
		std::format("wall reflection coverage below 0.5 for {} of {} pixels",
			WallPixels - WallCovered, WallPixels));
	MAHO_TEST_CHECK_MSG(Context, SkyIblError < 2.0e-3, std::format("pure-IBL mismatch {}", SkyIblError));
	if (WallCovered > 0)
	{
		const double MeanR = WallR / WallCovered, MeanB = WallB / WallCovered;
		MAHO_TEST_CHECK_MSG(Context, MeanR > MeanB * 2.0 && MeanR > 0.05,
			std::format("wall reflection R={} B={}", MeanR, MeanB));
	}

	// Roughness >= MaxRoughness: SSR fades to zero and the output is pure IBL.
	{
		FScreenSpaceReflectionsDesc Rough = Probe;
		Rough.Material.DefaultRoughness = 0.85f;
		F.Desc = Rough;
		MAHO_TEST_REQUIRE_MSG(Context, F.RunStage(Batch, View), F.Device.Error);
		MAHO_TEST_REQUIRE(Context, !F.ReflectResult.Fault &&
			F.ReflectResult.SsrPixels.size() == 4ull * 17u * 17u);
		double Worst = 0.0;
		U32 Checked = 0;
		for (U32 I = 0; I < 17u * 17u; ++I)
		{
			const U32* P = F.Device.Surface.Pixels.data() + 8ull * I;
			if ((P[6] & 1u) == 0u) continue;
			const FVec3 N = SurfaceNormalAt(F.Device.Surface, I);
			if (N.Y < 0.9f) continue;
			const U32* Out = F.ReflectResult.SsrPixels.data() + 4ull * I;
			MAHO_TEST_CHECK_MSG(Context, std::bit_cast<float>(Out[3]) == 0.0f,
				std::format("roughness pixel {} still has SSR coverage {}", I, std::bit_cast<float>(Out[3])));
			const FVec3 Pos = SurfaceWorldPositionAt(F.Device.Surface, View, I);
			const FVec3 V = Unit(FVec3{ View.Position.X - Pos.X, View.Position.Y - Pos.Y,
				View.Position.Z - Pos.Z });
			const FVec3 R = ReflectRay(V, N);
			const float NoV = std::clamp(N.X * V.X + N.Y * V.Y + N.Z * V.Z, 1.0e-4f, 1.0f);
			const FVec3 Radiance = R.Y >= 0.0f ? FVec3{ 0.08f, 0.16f, 0.80f } : FVec3{ 0.01f, 0.01f, 0.02f };
			const float E = EnvBrdfApprox(0.85f, NoV);
			const FVec3 Expected{ Radiance.X * E, Radiance.Y * E, Radiance.Z * E };
			for (int C = 0; C < 3; ++C)
			{
				const double Got = std::bit_cast<float>(Out[C]);
				const double Exp = C == 0 ? Expected.X : (C == 1 ? Expected.Y : Expected.Z);
				Worst = (std::max)(Worst, std::abs(Got - Exp) / (1.0 + std::abs(Exp)));
			}
			MAHO_TEST_CHECK(Context, std::bit_cast<float>(Out[0]) > 0.0f &&
				std::bit_cast<float>(Out[1]) > 0.0f && std::bit_cast<float>(Out[2]) > 0.0f);
			++Checked;
		}
		MAHO_TEST_CHECK_MSG(Context, Checked > 0 && Worst < 5.0e-3,
			std::format("high-roughness pure-IBL mismatch {}", Worst));
	}
	F.CloseStage(Context);
	}

	// The real Atmosphere IBL handles feed the same reflection pass end-to-end.
	{
		FReflectionDevice G;
		G.Device.Sources = { StageSun(Unit(FVec3{ 0.0f, 0.0f, 1.0f }), FVec3{ 1.0f, 0.30f, 0.10f }, 8.0f) };
		FScreenSpaceReflectionsDesc Atmos = Probe;
		Atmos.Ibl = {};
		Atmos.Ibl.AnalyticSky.Present = false;
		Atmos.Ssr.NumSteps = 16;
		MAHO_TEST_REQUIRE_MSG(Context, G.Begin(Context, Atmos, true), G.Device.Error);
		MAHO_TEST_REQUIRE_MSG(Context, G.RunStage(Batch, View), G.Device.Error);
		MAHO_TEST_REQUIRE(Context, !G.ReflectResult.Fault &&
			G.ReflectResult.SsrPixels.size() == 4ull * 17u * 17u);
		MAHO_TEST_CHECK(Context, G.ReflectResult.SsrHits > 0u);
		U32 Positive = 0;
		for (U32 I = 0; I < 17u * 17u; ++I)
		{
			const U32* P = G.Device.Surface.Pixels.data() + 8ull * I;
			const U32* Out = G.ReflectResult.SsrPixels.data() + 4ull * I;
			if ((P[6] & 1u) == 0u) continue;
			if (std::bit_cast<float>(Out[3]) == 0.0f)
			{
				MAHO_TEST_CHECK(Context, Finite(std::bit_cast<float>(Out[0])) &&
					Finite(std::bit_cast<float>(Out[1])) && Finite(std::bit_cast<float>(Out[2])) &&
					std::bit_cast<float>(Out[0]) + std::bit_cast<float>(Out[1]) +
					std::bit_cast<float>(Out[2]) > 0.0f);
				++Positive;
			}
		}
		MAHO_TEST_CHECK(Context, Positive > 0);
		G.CloseStage(Context);
	}
}

// ── 3) SSGI single-bounce colour bleed and temporal stability ────────────────────────────────────

void SsgiColorBleedBounce(Test::FCaseContext& Context)
{
	const FView View = StageView();
	FScreenSpaceReflectionsDesc Desc;
	Desc.Ssgi.Enabled = true;
	Desc.Ssgi.NumRays = 8;
	Desc.Ssgi.NumSteps = 32;
	Desc.Ssgi.MaxRadiance = 16.0f;
	Desc.Ssgi.TemporalFilter = true;
	Desc.Ssgi.TemporalBlendWeight = 0.9f;

	FReflectionDevice F;
	F.Device.Sources = { StageSun(Unit(FVec3{ 0.0f, 0.0f, 1.0f }), FVec3{ 1.0f, 0.05f, 0.05f }, 8.0f) };
	MAHO_TEST_REQUIRE_MSG(Context, F.Begin(Context, Desc, false), F.Device.Error);
	const FBatch Batch{ Session, true, { FloorChange(), WallChange() } };

	std::array<double, 3> Average{};
	for (U32 Frame = 0u; Frame < 3u; ++Frame)
	{
		F.FrameIndex = Frame;
		F.HasPreviousCamera = Frame > 0u;
		if (Frame > 0u) F.PreviousCamera = View;
		MAHO_TEST_REQUIRE_MSG(Context, F.RunStage(Batch, View), F.Device.Error);
		MAHO_TEST_REQUIRE(Context, !F.ReflectResult.Fault &&
			F.ReflectResult.SsgiPixels.size() == 4ull * 17u * 17u && F.ReflectResult.SsrPixels.empty());
		MAHO_TEST_CHECK(Context, F.ReflectResult.SsgiHits > 0u);
		double Sum = 0.0;
		U32 Count = 0;
		for (U32 I = 0; I < 17u * 17u; ++I)
		{
			const U32* P = F.Device.Surface.Pixels.data() + 8ull * I;
			const U32* Out = F.ReflectResult.SsgiPixels.data() + 4ull * I;
			const float R = std::bit_cast<float>(Out[0]), G = std::bit_cast<float>(Out[1]);
			const float B = std::bit_cast<float>(Out[2]), A = std::bit_cast<float>(Out[3]);
			MAHO_TEST_CHECK(Context, Finite(R) && Finite(G) && Finite(B) && Finite(A));
			if ((P[6] & 1u) == 0u)
			{
				// Uncovered / sky: the contract is exactly (0, 0, 0, 1).
				MAHO_TEST_CHECK_MSG(Context, Out[0] == 0u && Out[1] == 0u && Out[2] == 0u &&
					std::bit_cast<U32>(A) == std::bit_cast<U32>(1.0f),
					std::format("uncovered SSGI pixel {} is not (0,0,0,1)", I));
				continue;
			}
			const FVec3 N = SurfaceNormalAt(F.Device.Surface, I);
			if (N.Y >= 0.9f)
			{
				Sum += double(R) + double(G) + double(B);
				++Count;
			}
			if (Frame == 0u && N.Y >= 0.9f)
			{
				const FVec3 Pos = SurfaceWorldPositionAt(F.Device.Surface, View, I);
				if (Pos.Z < -2.0f && std::abs(Pos.X) < 1.0f && R > 0.0f)
				{
					MAHO_TEST_CHECK_MSG(Context, R > G * 2.0f && R > B * 2.0f,
						std::format("floor near wall is not red-dominated R={} G={} B={}", R, G, B));
				}
			}
		}
		MAHO_TEST_CHECK(Context, Count > 0u);
		Average[Frame] = Count ? Sum / double(Count) : 0.0;
	}
	MAHO_TEST_CHECK_MSG(Context, Average[0] > 0.0,
		"the colour-bleed frame must carry non-zero indirect light");
	MAHO_TEST_CHECK_MSG(Context, Average[2] < 2.0 * Average[0],
		std::format("temporal energy grew from {} to {}", Average[0], Average[2]));

	F.CloseStage(Context);
}

// ── 4) Full pipeline off-switch equivalence ──────────────────────────────────────────────────────

struct FPipelineDevice final
{
	FScopedTempDirectory Scratch;
	FEngineRuntime Runtime;
	std::shared_ptr<FLoadedRenderScene> Scene;
	IRHI* Rhi = nullptr;
	IRenderService* Render = nullptr;
	FTaskSystem* Tasks = nullptr;
	IVirtualFileSystem* Vfs = nullptr;
	FVFSMountHandle Mount{};
	std::string Error;
	U32 Sections{};

	bool Start(Test::FCaseContext& Context, bool WithAtmosphere = false)
	{
		const auto& Root = Scratch.Get();
		if (Root.empty() || !RenderInputFixture::Write(Root / "input")) return false;
		FEngineConfig Config;
		Config.NumWorkers = 2;
		Config.FramesInFlight = 2;
		Config.StartupModules = { "VFS", "Paths", "Config", "Log", "Name", "ECS", "Asset", "StandardAssets",
			"GameWorld", "SceneMirror", "ProjectImporter", "Platform", "ShaderProgram", "RHI", "Render",
			"GeometryGpu", "TextureGpu", "GpuScene" };
		if (WithAtmosphere) Config.StartupModules.emplace_back("Atmosphere");
		if (!Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config)) return false;
		auto* Importer = GetProjectImporter();
		Vfs = GetVFS();
		Rhi = GetRHI();
		Render = GetRenderService();
		Tasks = Runtime.GetTaskSystem();
		auto* Pool = Runtime.GetWorkerPool();
		auto* Library = GetShaderProgramLibrary();
		if (!Importer || !Vfs || !Rhi || !Render || !Tasks || !Pool || !Library) return false;
		FRenderAssetInputs Inputs;
		if (!Importer->LoadRenderAssetInputs(Root / "input", { false, { "A", "B" } }, Inputs, &Error) ||
			Inputs.Instances.empty()) return false;
		// The demo's 48-instance benchmark shape, built from the fixture asset.
		const FRenderAssetInstance Base = Inputs.Instances.back();
		Inputs.Instances.clear();
		for (U32 I = 0; I < 48u; ++I)
		{
			FRenderAssetInstance Row = Base;
			Row.Desc.InstanceId = "Cube" + std::to_string(I);
			Row.Desc.Name = Row.Desc.InstanceId;
			Row.EntityId = "Entity" + std::to_string(I);
			Row.Desc.Position = { (static_cast<float>(I % 8u) - 3.5f) * 1.5f,
				(static_cast<float>(I / 8u) - 2.5f) * 1.5f, 0.0f };
			Row.Desc.RotationEuler = { 0.0f, 0.0f, 0.0f };
			Row.Desc.Scale = { 0.5f, 0.5f, 0.5f };
			Row.InstanceGuid = ProjectImport::DeriveInstanceGuid(Inputs.WorldName, Row.Desc.InstanceId);
			for (auto& Binding : Row.Bindings)
				Binding.SlotGuid = ProjectImport::DeriveInstanceSlotGuid(Inputs.WorldName, Row.Desc.InstanceId,
					Binding.MaterialSlotIndex);
			Inputs.Instances.push_back(std::move(Row));
		}
		// The fixture's Leaf material is masked against a 2x2 texture whose only
		// opaque texel lies outside the triangle's UVs, so every fragment would
		// be cut. Make the benchmark instances opaque; the pipeline comparison is
		// about depth / surface / light readbacks, not alpha masking.
		for (auto& Material : Inputs.Materials)
			if (Material.MaterialId == "Leaf") Material.BlendModeType = 0u;
		FRenderAssetProducts Products;
		FRenderSceneIndex Index;
		FRenderScenePublication Publication;
		if (!BuildRenderAssets(Inputs, Root / "build", Products, Error) ||
			!BuildRenderSceneIndex(Inputs, Products, Index, Error) ||
			!PublishRenderScene(Index, FVirtualResourceCache(Root / "build"), Root / "scene", Publication, Error))
			return false;
		Mount = Vfs->MountPhysical("/Scene", WideToUtf8((Root / "scene").wstring()), 0, true);
		if (!Mount.IsValid()) return false;
		Scene = std::make_shared<FLoadedRenderScene>();
		if (!OpenRenderScene(*Vfs, "/Scene", Publication.Revision, *Scene, Error)) return false;
		if (!Library->LoadLibraryFromFile(
				WideToUtf8((GetExecutableDirectory() / "ShaderLibrary.bin").wstring()), KShaderRevision, &Error) ||
			!Rhi->InitializeForPlatform(Tasks->FramesInFlight(), Pool->GetParallelSlotCount()) ||
			!Rhi->IsHeadless() || !Render->Initialize(*Pool, Tasks->FramesInFlight())) return false;
		for (const auto& Instance : Scene->Index.Instances)
		{
			bool Found = false;
			for (const auto& Mesh : Scene->Index.Meshes)
				if (Mesh.Desc.MeshId == Instance.Desc.MeshId)
				{
					Sections += static_cast<U32>(Mesh.Sections.size());
					Found = true;
					break;
				}
			if (!Found) return false;
		}
		return Sections > 0u;
	}

	bool MakeSceneBudget(FScenePipelineBudget& Budget) const
	{
		if (!Scene) return false;
		Budget = {};
		Budget.JournalCapacity = 64;
		Budget.InstanceSlots = static_cast<U32>(Scene->Index.Instances.size() * 2u + 1u);
		Budget.InspectionSections = Sections;
		for (const auto& Resource : Scene->Resources)
		{
			const bool IsMesh = std::holds_alternative<GeometryBuilder::Pages::FDirectory>(Resource.Directory);
			auto& Reads = IsMesh ? Budget.Geometry.Reads : Budget.Texture.Reads;
			Reads.Requests = Reads.Workers = 1;
			for (const auto& Page : Resource.Reader.GetDirectory()->Pages)
			{
				Reads.StoredBytes = (std::max)(Reads.StoredBytes, Page.StoredBytes);
				Reads.DecodedBytes = (std::max)(Reads.DecodedBytes, Page.LogicalBytes);
			}
		}
		return true;
	}

	bool MakeViewBudget(FSceneViewBudget& Budget) const
	{
		if (!Scene) return false;
		U32 Nodes = 1;
		for (const auto& Resource : Scene->Resources)
			if (const auto* Geo = std::get_if<GeometryBuilder::Pages::FDirectory>(&Resource.Directory))
				Nodes = (std::max)(Nodes, static_cast<U32>((std::max)(Geo->Nodes.size(), std::size_t{ 1 })));
		Budget = {};
		Budget.MaxViews = 1;
		Budget.Clusters = 1024;
		Budget.Trim = false;
		Budget.AllowInspection = true;
		Budget.MaxPixels = 64u * 64u;
		Budget.MaskSamples = 0;
		Budget.Occlusion = false;
		Budget.LightSlots = 8;
		Budget.LightsPerTile = 8;
		Budget.RasterType = GpuScene::ERasterType::Hybrid;
		Budget.SurfaceResolve = true;
		Budget.SurfaceSamples = 0;
		Budget.DirectLighting = true;
		Budget.ShadowVisibility = true;
		Budget.IndirectLighting = true;
		Budget.Limits.Instances = static_cast<U32>(Scene->Index.Instances.size());
		Budget.Limits.Parts = Sections;
		Budget.Limits.Demands = 0;
		Budget.Limits.ScratchWords = static_cast<U32>(Scene->Index.Instances.size()) * Nodes;
		return Budget.Limits.Instances && Budget.Limits.Parts && Budget.Limits.ScratchWords;
	}

	~FPipelineDevice()
	{
		if (Vfs != nullptr && Mount.IsValid()) (void)Vfs->Unmount(Mount);
	}
};

struct FPipelineSnapshot
{
	FRDGPlan Planned{};
	bool ReflectionsEmpty{};
	U32 ReflectionResults{};
	bool MaterialsEmpty{};
	U32 MaterialResults{};
	U32 MaterialCovered{};
	std::vector<U32> ReflectionSsrPixels, ReflectionSsgiPixels;
	std::vector<U32> DepthHeader, Depth, Visibility, Pyramid;
	std::vector<U32> SurfaceHeader, SurfacePixels, SurfaceSamples;
	std::vector<U32> DirectHeader, DirectTerms, DirectPixels, ShadowReport, ShadowTerms, ShadowPixels;
	std::vector<U32> IndirectHeader, IndirectIrradiance, IndirectPixels;
};

bool RunPipelineOnce(FPipelineDevice& Device, const FSceneViewBudget& Budget, FPipelineSnapshot& Snap,
	std::string& Error)
{
	FScenePipelineBudget SceneBudget;
	if (!Device.MakeSceneBudget(SceneBudget)) { Error = "scene budget failed"; return false; }
	const GpuScene::FView PipelineCamera{ 1, 0, { 0.0f, 0.0f, 20.0f }, { 0.0f, 0.0f, 0.0f }, KPi / 3.0f, 0.5f, 200.0f,
		64, 64, 0 };
	FRenderScenePipeline Pipeline(*Device.Rhi, *Device.Render, *Device.Tasks);
	if (!Pipeline.Open(Device.Scene, SceneBudget, Error)) return false;
	bool Ok = false;
	do
	{
		if (!Pipeline.EnableViews(Budget, Error)) break;
		FSceneRequest Request;
		const GpuScene::FView Cameras[] = { PipelineCamera };
		Request.Cameras = Cameras;
		Request.InspectViews = true;
		FSceneSubmission Submission;
		if (Pipeline.Submit(Request, Submission, Error) != ESceneSubmissionType::Submitted) break;
		if (!WaitForEpoch(*Device.Rhi, Submission.Receipt.Epoch)) { Error = "pipeline epoch timeout"; break; }
		FSceneFeedback Feedback;
		if (!Pipeline.Consume(Submission, Feedback, Error)) break;
		if (Feedback.Depths.size() != 1u || Feedback.Surfaces.size() != 1u ||
			Feedback.DirectLights.size() != 1u || Feedback.IndirectLights.size() != 1u)
		{
			Error = "pipeline feedback lanes missing";
			break;
		}
		const auto& D = Feedback.Depths[0];
		const auto& S = Feedback.Surfaces[0];
		const auto& L = Feedback.DirectLights[0];
		const auto& E = Feedback.IndirectLights[0];
		Snap = {};
		Snap.Planned = Submission.Planned;
		Snap.ReflectionsEmpty = Feedback.ScreenSpaceReflections.empty();
		Snap.ReflectionResults = static_cast<U32>(Feedback.ScreenSpaceReflections.size());
		Snap.MaterialsEmpty = Feedback.MaterialResults.empty();
		Snap.MaterialResults = static_cast<U32>(Feedback.MaterialResults.size());
		Snap.MaterialCovered = Feedback.MaterialResults.empty()?0u:Feedback.MaterialResults[0].Covered;
		if (!Feedback.ScreenSpaceReflections.empty())
		{
			Snap.ReflectionSsrPixels = Feedback.ScreenSpaceReflections[0].SsrPixels;
			Snap.ReflectionSsgiPixels = Feedback.ScreenSpaceReflections[0].SsgiPixels;
		}
		Snap.DepthHeader.assign(D.Header.begin(), D.Header.end());
		Snap.Depth = D.Depth;
		Snap.Visibility = D.Visibility;
		Snap.Pyramid = D.Pyramid;
		Snap.SurfaceHeader.assign(S.Header.begin(), S.Header.end());
		Snap.SurfacePixels = S.Pixels;
		Snap.SurfaceSamples = S.Samples;
		Snap.DirectHeader.assign(L.Header.begin(), L.Header.end());
		Snap.DirectTerms = L.Terms;
		Snap.DirectPixels = L.Pixels;
		Snap.ShadowReport.assign(L.ShadowReport.begin(), L.ShadowReport.end());
		Snap.ShadowTerms = L.ShadowTerms;
		Snap.ShadowPixels = L.ShadowPixels;
		Snap.IndirectHeader.assign(E.Header.begin(), E.Header.end());
		Snap.IndirectIrradiance = E.Irradiance;
		Snap.IndirectPixels = E.Pixels;
		Ok = true;
	} while (false);
	if (!Pipeline.Close())
	{
		if (Error.empty()) Error = "pipeline close failed";
		Ok = false;
	}
	return Ok;
}

void SsrSsgiDisabledEquivalence(Test::FCaseContext& Context)
{
	// The Wave 2A fields are the last two, default-off members of the budget.
	FSceneViewBudget Defaults{};
	MAHO_TEST_CHECK(Context, !Defaults.ScreenSpaceReflections.AnyEnabled() &&
		!Defaults.ScreenSpaceReflections.Ssr.Enabled && !Defaults.ScreenSpaceReflections.Ssgi.Enabled &&
		!Defaults.AtmosphereIbl.bEnable && Defaults.VolumetricFogTemporal);

	FPipelineSnapshot A, B;
	std::string Error;
	// Each configuration runs in a fresh runtime so its GPU world gets the same
	// registration generation; the two readbacks are then compared byte for
	// byte, including the inspection-only surface signature.
	const auto RunOne = [&](bool ExplicitOff, FPipelineSnapshot& Snap) -> bool
	{
		FPipelineDevice Device;
		if (!Device.Start(Context)) { Error = Device.Error; return false; }
		FSceneViewBudget Budget;
		if (!Device.MakeViewBudget(Budget)) { Error = "view budget failed"; return false; }
		// Baseline leaves the Wave 2A fields at their constructed defaults. The
		// other run spells the same state explicitly.
		if (ExplicitOff)
		{
			Budget.ScreenSpaceReflections = GpuScene::FScreenSpaceReflectionsDesc{};
			Budget.AtmosphereIbl.bEnable = false;
		}
		const bool Ok = RunPipelineOnce(Device, Budget, Snap, Error);
		MAHO_TEST_CHECK(Context, Device.Render != nullptr && Device.Rhi != nullptr);
		if (Device.Render != nullptr) Device.Render->Shutdown();
		MAHO_TEST_CHECK(Context, Device.Rhi != nullptr && Device.Rhi->GetLiveResourceCount() == 0u);
		if (Device.Rhi != nullptr)
		{
			Device.Rhi->ShutdownDevice();
			MAHO_TEST_CHECK(Context, Device.Rhi->GetLastReclaimedLeakCount() == 0u);
			MAHO_TEST_CHECK(Context, Device.Rhi->GetValidationErrorCount() == 0u);
			MAHO_TEST_CHECK(Context, Device.Rhi->GetValidationWarningCount() == 0u);
		}
		return Ok;
	};
	MAHO_TEST_REQUIRE_MSG(Context, RunOne(false, A), Error);
	Error.clear();
	MAHO_TEST_REQUIRE_MSG(Context, RunOne(true, B), Error);

	MAHO_TEST_CHECK(Context, A.ReflectionsEmpty && B.ReflectionsEmpty);
	MAHO_TEST_CHECK_MSG(Context, A.Planned.Buffers == B.Planned.Buffers &&
		A.Planned.Textures == B.Planned.Textures && A.Planned.Passes == B.Planned.Passes,
		std::format("plan mismatch ({},{},{}) vs ({},{},{})", A.Planned.Buffers, A.Planned.Textures,
			A.Planned.Passes, B.Planned.Buffers, B.Planned.Textures, B.Planned.Passes));
	MAHO_TEST_CHECK_MSG(Context, A.DepthHeader == B.DepthHeader && A.Depth == B.Depth &&
		A.Visibility == B.Visibility && A.Pyramid == B.Pyramid, "depth readback differs");
	MAHO_TEST_CHECK_MSG(Context, A.SurfaceHeader == B.SurfaceHeader && A.SurfacePixels == B.SurfacePixels &&
		A.SurfaceSamples == B.SurfaceSamples, "surface readback differs");
	MAHO_TEST_CHECK_MSG(Context, A.DirectHeader == B.DirectHeader && A.DirectTerms == B.DirectTerms &&
		A.DirectPixels == B.DirectPixels && A.ShadowReport == B.ShadowReport &&
		A.ShadowTerms == B.ShadowTerms && A.ShadowPixels == B.ShadowPixels, "direct readback differs");
	MAHO_TEST_CHECK_MSG(Context, A.IndirectHeader == B.IndirectHeader &&
		A.IndirectIrradiance == B.IndirectIrradiance && A.IndirectPixels == B.IndirectPixels,
		"indirect readback differs");
	// The readbacks must actually carry the scene (not two empty lanes).
	MAHO_TEST_CHECK(Context, A.Depth.size() == 64ull * 64ull &&
		A.SurfacePixels.size() == 64ull * 64ull * GpuScene::KSurfacePixelWords &&
		A.DirectPixels.size() == 64ull * 64ull * GpuScene::KDirectPixelWords &&
		A.IndirectPixels.size() == 64ull * 64ull * GpuScene::KIndirectPixelWords);
	MAHO_TEST_CHECK_MSG(Context, A.SurfaceHeader[10] == 0u && A.SurfaceHeader[13] != 0u,
		std::format("surface fault={} covered={} samples={}", A.SurfaceHeader[10], A.SurfaceHeader[13],
			A.SurfaceHeader[12]));

	// The enabled path is exercised end to end as well: Atmosphere IBL handles
	// feed the reflection pass beside the sky/fog passes, and the accumulated
	// FRDGPlan must still equal what the graph records.
	{
		FPipelineDevice Device;
		MAHO_TEST_REQUIRE_MSG(Context, Device.Start(Context, true), Device.Error);
		auto* Atmos = GetAtmosphere();
		MAHO_TEST_REQUIRE_MSG(Context, Atmos != nullptr, "Atmosphere service missing");
		FAtmosphereConfig Config;
		Config.Ibl.bEnable = true;
		Config.Ibl.SpecularCubeSize = 64;
		MAHO_TEST_REQUIRE_MSG(Context, Atmos->Initialize(Config), "Atmosphere initialization failed");
		FSceneViewBudget Budget;
		MAHO_TEST_REQUIRE(Context, Device.MakeViewBudget(Budget));
		Budget.ScreenSpaceReflections.Ssr.Enabled = true;
		Budget.ScreenSpaceReflections.Ssr.NumSteps = 16;
		Budget.ScreenSpaceReflections.Ssgi.Enabled = true;
		Budget.ScreenSpaceReflections.Material.DefaultRoughness = 0.25f;
		Budget.AtmosphereIbl = Config.Ibl;
		Budget.SkyAtmosphere = true;
		Budget.VolumetricFog = false;
		FPipelineSnapshot Enabled;
		std::string SmokeError;
		MAHO_TEST_REQUIRE_MSG(Context, RunPipelineOnce(Device, Budget, Enabled, SmokeError), SmokeError);
		MAHO_TEST_CHECK(Context, !Enabled.ReflectionsEmpty && Enabled.ReflectionResults == 1u);
		MAHO_TEST_CHECK(Context, Enabled.Planned.Passes > A.Planned.Passes);
		Atmos->Shutdown();
		Device.Render->Shutdown();
		MAHO_TEST_CHECK(Context, Device.Rhi->GetLiveResourceCount() == 0u);
		Device.Rhi->ShutdownDevice();
		MAHO_TEST_CHECK(Context, Device.Rhi->GetLastReclaimedLeakCount() == 0u);
		MAHO_TEST_CHECK(Context, Device.Rhi->GetValidationErrorCount() == 0u);
		MAHO_TEST_CHECK(Context, Device.Rhi->GetValidationWarningCount() == 0u);
	}
}
// ── 5) Wave 2M MaterialGBuffer + Wave 2A SSR/SSGI + Wave 2C AAA linkage ─────

void PbrMaterialReflectionLinkage(Test::FCaseContext& Context)
{
	// (a) The Default preset is a pure no-op for the PBR / IBL / SSR / SSGI
	// switches: a fresh budget keeps every mechanism off and an explicitly
	// armed budget keeps its values untouched.
	{
		FSceneViewBudget Fresh{};
		MAHO_TEST_CHECK(Context, !Fresh.PbrMaterial.Enabled && !Fresh.AtmosphereIbl.bEnable &&
			!Fresh.ScreenSpaceReflections.Ssr.Enabled && !Fresh.ScreenSpaceReflections.Ssgi.Enabled);
		const FSceneViewBudget Copy = Fresh;
		ApplyQualityPresetToSceneBudget(EQualityPresetType::Default, 1.0f, Fresh);
		MAHO_TEST_CHECK(Context, !Fresh.PbrMaterial.Enabled &&
			Fresh.PbrMaterial.EnergyConservation==Copy.PbrMaterial.EnergyConservation &&
			!Fresh.AtmosphereIbl.bEnable &&
			Fresh.ScreenSpaceReflections.Ssr.Enabled==Copy.ScreenSpaceReflections.Ssr.Enabled &&
			Fresh.ScreenSpaceReflections.Ssgi.Enabled==Copy.ScreenSpaceReflections.Ssgi.Enabled);
		FSceneViewBudget Armed{};
		Armed.PbrMaterial.Enabled = true;
		Armed.PbrMaterial.EnergyConservation = false;
		Armed.AtmosphereIbl.bEnable = true;
		Armed.ScreenSpaceReflections.Ssr.Enabled = true;
		Armed.ScreenSpaceReflections.Ssgi.Enabled = true;
		const FSceneViewBudget Before = Armed;
		ApplyQualityPresetToSceneBudget(EQualityPresetType::Default, 1.0f, Armed);
		MAHO_TEST_CHECK(Context, Armed.PbrMaterial.Enabled==Before.PbrMaterial.Enabled &&
			Armed.PbrMaterial.EnergyConservation==Before.PbrMaterial.EnergyConservation &&
			Armed.AtmosphereIbl.bEnable==Before.AtmosphereIbl.bEnable &&
			Armed.ScreenSpaceReflections.Ssr.Enabled==Before.ScreenSpaceReflections.Ssr.Enabled &&
			Armed.ScreenSpaceReflections.Ssgi.Enabled==Before.ScreenSpaceReflections.Ssgi.Enabled);
	}

	// (b) The AAA preset arms PBR + sky IBL + SSR + SSGI in one switch.
	{
		FSceneViewBudget Budget{};
		ApplyQualityPresetToSceneBudget(EQualityPresetType::Aaa, 0.67f, Budget);
		MAHO_TEST_CHECK(Context, Budget.PbrMaterial.Enabled && Budget.PbrMaterial.EnergyConservation);
		MAHO_TEST_CHECK(Context, Budget.AtmosphereIbl.bEnable);
		MAHO_TEST_CHECK(Context, Budget.ScreenSpaceReflections.Ssr.Enabled &&
			Budget.ScreenSpaceReflections.Ssgi.Enabled);
	}

	// (c) PackedMaterialGBuffer=true decodes the Wave 2M compact GBuffer before
	// the SSR trace. The synthetic red metal is far from the FSsr defaults, so
	// the decoded run must differ from the non-packed default run. Both runs
	// require finite output and finish with zero validation errors and leaks.
	const FView View = StageView();
	const FScreenSpaceReflectionsDesc Probe = [] {
		FScreenSpaceReflectionsDesc D;
		D.Ssr.Enabled = true;
		D.Ssr.NumRays = 4;
		D.Ssr.NumSteps = 16;
		D.Ssr.MaxRoughness = 0.7f;
		D.Ssr.Intensity = 1.0f;
		D.Ssr.Thickness = 0.5f;
		D.Ssr.TemporalFilter = false;
		D.Ssgi.Enabled = true;
		D.Ssgi.NumRays = 8;
		D.Ssgi.NumSteps = 16;
		D.Ssgi.MaxRayDistance = 20.0f;
		D.Ssgi.TemporalFilter = false;
		D.Material.DefaultRoughness = 0.25f;
		D.Material.DefaultMetallic = 0.0f;
		D.Material.DefaultSpecular = 0.5f;
		D.Ibl.Intensity = 1.0f;
		D.Ibl.AnalyticSky.Present = true;
		D.Ibl.AnalyticSky.Color = { 0.08f, 0.16f, 0.80f };
		D.Ibl.AnalyticSky.Lower = { 0.01f, 0.01f, 0.02f };
		D.Ibl.AnalyticSky.Intensity = 1.0f;
		return D;
	}();
	const FBatch Batch{ Session, true, { FloorChange(), WallChange() } };
	std::vector<U32> PackedSsr;
	{
		FReflectionDevice F;
		F.Device.Sources = { StageSun(Unit(FVec3{ 0.0f, 0.0f, 1.0f }), FVec3{ 1.0f, 0.30f, 0.10f }, 8.0f) };
		MAHO_TEST_REQUIRE_MSG(Context, F.Begin(Context, Probe, false, true), F.Device.Error);
		MAHO_TEST_REQUIRE_MSG(Context, F.RunStage(Batch, View), F.Device.Error);
		MAHO_TEST_REQUIRE(Context, !F.ReflectResult.Fault &&
			F.ReflectResult.SsrPixels.size() == 4ull * 17u * 17u &&
			F.ReflectResult.SsgiPixels.size() == 4ull * 17u * 17u);
		MAHO_TEST_CHECK(Context, F.ReflectResult.SsrHits > 0u);
		bool AllFinite = true;
		for (const U32 Word : F.ReflectResult.SsrPixels)
			AllFinite = AllFinite && Finite(std::bit_cast<float>(Word));
		for (const U32 Word : F.ReflectResult.SsgiPixels)
			AllFinite = AllFinite && Finite(std::bit_cast<float>(Word));
		MAHO_TEST_CHECK_MSG(Context, AllFinite, "packed MaterialGBuffer SSR/SSGI output is not finite");
		PackedSsr = F.ReflectResult.SsrPixels;
		F.CloseStage(Context);
	}
	{
		FReflectionDevice F;
		F.Device.Sources = { StageSun(Unit(FVec3{ 0.0f, 0.0f, 1.0f }), FVec3{ 1.0f, 0.30f, 0.10f }, 8.0f) };
		MAHO_TEST_REQUIRE_MSG(Context, F.Begin(Context, Probe, false, false), F.Device.Error);
		MAHO_TEST_REQUIRE_MSG(Context, F.RunStage(Batch, View), F.Device.Error);
		MAHO_TEST_CHECK(Context, F.ReflectResult.SsrPixels.size() == PackedSsr.size());
		bool Diff = false;
		if (F.ReflectResult.SsrPixels.size() == PackedSsr.size())
			for (U32 I = 0u; I < PackedSsr.size(); ++I)
				if (F.ReflectResult.SsrPixels[I] != PackedSsr[I]) { Diff = true; break; }
		MAHO_TEST_CHECK_MSG(Context, Diff, "packed MaterialGBuffer did not change the SSR result");
		F.CloseStage(Context);
	}

	// (d) The project pipeline links the same-frame Material GBuffer into the
	// reflection descriptor and folds SSR/SSGI into the HDR export. This is a
	// real device run with inspection readbacks, validation and leak checks.
	{
		FPipelineDevice Device;
		MAHO_TEST_REQUIRE_MSG(Context, Device.Start(Context, true), Device.Error);
		auto* Atmos = GetAtmosphere();
		MAHO_TEST_REQUIRE_MSG(Context, Atmos != nullptr, "Atmosphere service missing");
		FAtmosphereConfig Config;
		Config.Ibl.bEnable = true;
		Config.Ibl.SpecularCubeSize = 64;
		MAHO_TEST_REQUIRE_MSG(Context, Atmos->Initialize(Config), "Atmosphere initialization failed");
		FSceneViewBudget Budget;
		MAHO_TEST_REQUIRE(Context, Device.MakeViewBudget(Budget));
		Budget.PbrMaterial.Enabled = true;
		Budget.PbrMaterial.EnergyConservation = true;
		Budget.ScreenSpaceReflections.Ssr.Enabled = true;
		Budget.ScreenSpaceReflections.Ssr.NumSteps = 16;
		Budget.ScreenSpaceReflections.Ssgi.Enabled = true;
		Budget.AtmosphereIbl = Config.Ibl;
		Budget.SkyAtmosphere = true;
		Budget.VolumetricFog = false;
		FPipelineSnapshot Linked;
		std::string LinkError;
		MAHO_TEST_REQUIRE_MSG(Context, RunPipelineOnce(Device, Budget, Linked, LinkError), LinkError);
		MAHO_TEST_CHECK(Context, !Linked.ReflectionsEmpty && Linked.ReflectionResults == 1u);
		MAHO_TEST_CHECK(Context, !Linked.MaterialsEmpty && Linked.MaterialResults == 1u &&
			Linked.MaterialCovered > 0u);
		MAHO_TEST_CHECK(Context, Linked.ReflectionSsrPixels.size() == 4ull * 64u * 64u &&
			Linked.ReflectionSsgiPixels.size() == 4ull * 64u * 64u);
		bool AllFinite = true;
		for (const U32 Word : Linked.ReflectionSsrPixels)
			AllFinite = AllFinite && Finite(std::bit_cast<float>(Word));
		for (const U32 Word : Linked.ReflectionSsgiPixels)
			AllFinite = AllFinite && Finite(std::bit_cast<float>(Word));
		MAHO_TEST_CHECK_MSG(Context, AllFinite, "pipeline linked SSR/SSGI output is not finite");
		Atmos->Shutdown();
		Device.Render->Shutdown();
		MAHO_TEST_CHECK(Context, Device.Rhi->GetLiveResourceCount() == 0u);
		Device.Rhi->ShutdownDevice();
		MAHO_TEST_CHECK(Context, Device.Rhi->GetLastReclaimedLeakCount() == 0u);
		MAHO_TEST_CHECK(Context, Device.Rhi->GetValidationErrorCount() == 0u);
		MAHO_TEST_CHECK(Context, Device.Rhi->GetValidationWarningCount() == 0u);
	}
}
} // namespace

MAHO_TEST_CASE("GpuScene.IblShAndPrefilter", IblShAndPrefilter)
MAHO_TEST_CASE("GpuScene.SsrMirrorHitAndIblFallback", SsrMirrorHitAndIblFallback)
MAHO_TEST_CASE("GpuScene.SsgiColorBleedBounce", SsgiColorBleedBounce)
MAHO_TEST_CASE("GpuScene.SsrSsgiDisabledEquivalence", SsrSsgiDisabledEquivalence)
MAHO_TEST_CASE("GpuScene.PbrMaterialReflectionLinkage", PbrMaterialReflectionLinkage)
