/// @file
/// @brief The long-lived contract tests for the PostProcess plugin's temporal anti-aliasing:
///        static / moving reprojection, the deterministic Halton jitter, the YCoCg variance clip, the
///        reversible Karis HDR weighting, and a real headless-Vulkan 1px-edge convergence run with
///        multiple `HistoryViewId`s.
///
/// The CPU cases go through `IPostProcessService` across the DLL boundary (no shared `.lib`); the GPU
/// case boots the real device, loads `ShaderLibrary.bin` and records `PostProcess.RecordPostProcess`
/// directly into a command list, so it exercises the exact SPIR-V the shipping chain runs.
#include "TestFramework.h"
#include "PlayerTestProcess.h"

#include <Math/IMath.h>
#include <PostProcess/IPostProcess.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <Runtime/EngineRuntime.h>
#include <Shader/IShaderProgramLibrary.h>
#include <ShaderRevision.generated.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace
{
using namespace Maho;
using namespace Maho::Test::PlayerProcess;

[[nodiscard]] bool Nearly(float Actual, float Expected, float Tolerance)
{
	return std::fabs(Actual - Expected) <= Tolerance;
}

[[nodiscard]] bool NearlyUv(const FVec2& Actual, const FVec2& Expected, float Tolerance)
{
	return Nearly(Actual.X, Expected.X, Tolerance) && Nearly(Actual.Y, Expected.Y, Tolerance);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The CPU half
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Installs `PostProcess` only (no RHI / Render): the whole CPU reference must work headless.
struct FCpuFixture
{
	FEngineRuntime       Runtime;
	IPostProcessService* Post = nullptr;

	bool Start(::Maho::Test::FCaseContext& Context)
	{
		FEngineConfig Config;
		Config.NumWorkers     = 1;
		Config.StartupModules = { "Paths", "Config", "Log", "PostProcess" };
		if (!Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config))
		{
			return false;
		}
		Post = GetService<IPostProcessService>();
		return Post != nullptr;
	}

	void Stop() { Runtime.Shutdown(); }
};

[[nodiscard]] FMat4 MakeProjectionFor(float Aspect)
{
	return FMat4::Perspective(KPi * 0.5f, Aspect, 0.1f, 100.0f);
}

// ── 1) Static reprojection: the history grid is unjittered ─────────────────────────────────────

void StaticReprojectionZeroMotion(::Maho::Test::FCaseContext& Context)
{
	FCpuFixture Fixture;
	MAHO_TEST_REQUIRE(Context, Fixture.Start(Context));
	IPostProcessService& Post = *Fixture.Post;

	constexpr std::uint32_t Width  = 640u;
	constexpr std::uint32_t Height = 360u;
	const FMat4 Projection      = MakeProjectionFor(16.0f / 9.0f);
	const FMat4 CurrInvViewProj = PostProcessInvertMatrix(Projection);
	// A static camera: `PrevViewProj == CurrViewProj` and `CurrInvViewProj` is its inverse.
	const FMat4 PrevViewProj = Projection;

	const FVec2 Jitters[] = {
		{ 0.0f, 0.0f },
		{ 0.37f, -0.21f },
		{ -0.499f, 0.499f },
		{ 0.125f, 0.375f },
	};
	const FVec2 PrevJitters[] = {
		{ 0.41f, -0.33f },
		{ -0.4f, 0.3f },
		{ 0.2f, 0.1f },
		{ -0.25f, 0.45f },
	};
	const FVec2 Pixels[] = {
		{ 0.5f, 0.5f },
		{ 0.31f, 0.42f },
		{ 0.93f, 0.07f },
		{ 0.5f + (0.5f / static_cast<float>(Width)), 0.5f + (0.5f / static_cast<float>(Height)) },
	};
	const float Depths[] = { 0.25f, 0.6f, 0.9f };

	for (std::size_t Index = 0; Index < std::size(Jitters); ++Index)
	{
		for (const float Depth : Depths)
		{
			const FTaaReprojection Result = Post.ComputeStaticReprojectionCpu(CurrInvViewProj,
				PrevViewProj, Depth, Pixels[Index], Jitters[Index], PrevJitters[Index], Width, Height);
			MAHO_TEST_CHECK(Context, Result.bValid);
			// Static camera => zero motion and the SAME pixel centre, independent of BOTH jitters. The
			// historical implementation added `PrevJitterPixels`, which moved this off the centre every
			// frame (the half-pixel drift bug).
			MAHO_TEST_CHECK_MSG(Context, NearlyUv(Result.HistoryUv, Pixels[Index], 1.0e-5f),
				"a static camera must sample history at exactly the output pixel centre");
			MAHO_TEST_CHECK_MSG(Context, Result.VelocityUv.Length() <= 1.0e-5f,
				"a static camera must produce a zero velocity");
		}
	}
	Fixture.Stop();
}

// ── 2) Moving camera: analytic reprojection, sign and jitter cancellation ──────────────────────

void MotionReprojectionAnalytic(::Maho::Test::FCaseContext& Context)
{
	FCpuFixture Fixture;
	MAHO_TEST_REQUIRE(Context, Fixture.Start(Context));
	IPostProcessService& Post = *Fixture.Post;

	constexpr std::uint32_t Width  = 640u;
	constexpr std::uint32_t Height = 360u;
	const FMat4 Projection    = MakeProjectionFor(16.0f / 9.0f);
	const FMat4 CurrInvViewProj = PostProcessInvertMatrix(Projection);

	// A known world point plus a current camera with an identity view. The pixel centre is chosen so
	// that `Uv - Jitter` is the point's exact projection: the helper must reconstruct exactly `World`.
	const FVec3 World{ 0.3f, 0.2f, -5.0f };
	const FVec4 CurrentClip = Projection * FVec4{ World.X, World.Y, World.Z, 1.0f };
	const FVec2 CurrentUv{ ((CurrentClip.X / CurrentClip.W) * 0.5f) + 0.5f,
		((CurrentClip.Y / CurrentClip.W) * 0.5f) + 0.5f };
	const float Depth = CurrentClip.Z / CurrentClip.W;
	const FVec2 Jitter{ 0.3f, -0.45f };
	const FVec2 PrevJitter{ 0.2f, 0.1f };
	const FVec2 Uv{ CurrentUv.X + (Jitter.X / static_cast<float>(Width)),
		CurrentUv.Y + (Jitter.Y / static_cast<float>(Height)) };

	struct FCameraMove
	{
		FMat4       PrevView;
		bool        bCheckTranslationSign;
	};
	const FCameraMove Moves[] = {
		{ FMat4::Translation(FVec3{ -1.0f, 0.0f, 0.0f }), true },
		{ FMat4::RotationY(0.2f), false },
		{ FMat4::Translation(FVec3{ -0.6f, 0.25f, 0.0f }) * FMat4::RotationY(-0.15f), false },
	};

	for (const FCameraMove& Move : Moves)
	{
		const FMat4 PrevViewProj = Projection * Move.PrevView;
		const FTaaReprojection Result = Post.ComputeStaticReprojectionCpu(CurrInvViewProj,
			PrevViewProj, Depth, Uv, Jitter, PrevJitter, Width, Height);
		MAHO_TEST_REQUIRE(Context, Result.bValid);

		// The analytic expectation: the known world point projected by the previous view-projection,
		// minus the UNJITTERED current position. The history is then `Uv + MotionUv`, i.e. the motion
		// carries the CURRENT jitter (so the unjittered surface lands on the unjittered current spot).
		const FVec4 PrevClip = PrevViewProj * FVec4{ World.X, World.Y, World.Z, 1.0f };
		const FVec2 PrevUv{ ((PrevClip.X / PrevClip.W) * 0.5f) + 0.5f,
			((PrevClip.Y / PrevClip.W) * 0.5f) + 0.5f };
		const FVec2 ExpectedMotion = PrevUv - CurrentUv;
		const FVec2 ExpectedHistory{ Uv.X + ExpectedMotion.X, Uv.Y + ExpectedMotion.Y };

		MAHO_TEST_CHECK_MSG(Context, NearlyUv(Result.VelocityUv, ExpectedMotion, 2.0e-5f),
			"the moving camera velocity must match the analytic projection");
		MAHO_TEST_CHECK_MSG(Context, NearlyUv(Result.HistoryUv, ExpectedHistory, 2.0e-5f),
			"the history lookup must be Uv + analytic motion");
		if (Move.bCheckTranslationSign)
		{
			MAHO_TEST_CHECK_MSG(Context, Result.VelocityUv.X < 0.0f,
				"a camera translated in +X moves the world point to the LEFT of the previous frame");
		}
	}
	Fixture.Stop();
}

// ── 3) Halton jitter, YCoCg variance clip and the reversible Karis weighting ────────────────────

void HaltonVarianceClipAndKaris(::Maho::Test::FCaseContext& Context)
{
	FCpuFixture Fixture;
	MAHO_TEST_REQUIRE(Context, Fixture.Start(Context));
	IPostProcessService& Post = *Fixture.Post;

	// Halton(2, 3): an 8- and a 16-phase sequence each visit every phase exactly once, all inside
	// [-0.5, 0.5), and the same frame always produces the same offset.
	for (const std::uint32_t Phases : { 8u, 16u })
	{
		std::array<FVec2, 16> Seen{};
		for (std::uint32_t Frame = 0; Frame < Phases; ++Frame)
		{
			const FVec2 Jitter = PostProcessHaltonJitter(Frame, Phases, 1920u, 1080u);
			MAHO_TEST_CHECK_MSG(Context,
				Jitter.X >= -0.5f && Jitter.X < 0.5f && Jitter.Y >= -0.5f && Jitter.Y < 0.5f,
				"Halton jitter must stay inside [-0.5, 0.5)");
			MAHO_TEST_CHECK(Context, NearlyUv(Jitter,
				PostProcessHaltonJitter(Frame, Phases, 1920u, 1080u), 0.0f));
			for (std::uint32_t Prior = 0; Prior < Frame; ++Prior)
			{
				MAHO_TEST_CHECK_MSG(Context, !NearlyUv(Jitter, Seen[Prior], 0.0f),
					"a Halton period must not repeat a phase");
			}
			Seen[Frame] = Jitter;
		}
	}
	MAHO_TEST_CHECK(Context, NearlyUv(PostProcessHaltonJitter(0u, 8u, 0u, 0u), FVec2{ 0.0f, 0.0f },
		0.0f));

	// Variance clip, one sample: the box collapses to that sample.
	{
		const FVec3 Only{ 0.25f, 0.25f, 0.25f };
		const FVec3 Clipped = Post.VarianceClipCpu(FVec3{ 5.0f, 5.0f, 5.0f },
			std::span<const FVec3>(&Only, 1), 1.25f);
		MAHO_TEST_CHECK(Context, Nearly(Clipped.X, Only.X, 1.0e-5f)
			&& Nearly(Clipped.Y, Only.Y, 1.0e-5f) && Nearly(Clipped.Z, Only.Z, 1.0e-5f));
	}
	// An empty neighbourhood is the identity (a caller with no samples must not lose its history).
	{
		const FVec3 History{ 0.4f, 0.2f, 0.1f };
		const FVec3 Clipped = Post.VarianceClipCpu(History, std::span<const FVec3>(), 1.25f);
		MAHO_TEST_CHECK(Context, Nearly(Clipped.X, History.X, 0.0f)
			&& Nearly(Clipped.Y, History.Y, 0.0f) && Nearly(Clipped.Z, History.Z, 0.0f));
	}
	// Gamma = 0: the sigma box collapses onto the mean of the samples (still intersected with the AABB).
	{
		std::array<FVec3, 9> Samples{};
		float Sum = 0.0f;
		for (std::size_t Index = 0; Index < Samples.size(); ++Index)
		{
			const float Value = 0.05f + (static_cast<float>(Index) * 0.1f);
			Samples[Index] = FVec3{ Value, Value, Value };
			Sum += Value;
		}
		const float Mean = Sum / static_cast<float>(Samples.size());
		const FVec3 Clipped = Post.VarianceClipCpu(FVec3{ 100.0f, 100.0f, 100.0f },
			std::span<const FVec3>(Samples.data(), Samples.size()), 0.0f);
		MAHO_TEST_CHECK(Context, Nearly(Clipped.X, Mean, 1.0e-5f)
			&& Nearly(Clipped.Y, Mean, 1.0e-5f) && Nearly(Clipped.Z, Mean, 1.0e-5f));
	}
	// A wide gamma degenerates to the AABB: a 5.0 history is clipped to the 1.0 maximum sample.
	{
		std::array<FVec3, 9> Samples{};
		for (std::size_t Index = 0; Index < Samples.size(); ++Index)
		{
			const float Value = ((Index & 1u) == 0u) ? 0.1f : 1.0f;
			Samples[Index] = FVec3{ Value, Value, Value };
		}
		const FVec3 Clipped = Post.VarianceClipCpu(FVec3{ 5.0f, 5.0f, 5.0f },
			std::span<const FVec3>(Samples.data(), Samples.size()), 100.0f);
		MAHO_TEST_CHECK(Context, Nearly(Clipped.X, 1.0f, 1.0e-5f));
		MAHO_TEST_CHECK(Context, Clipped.X >= 0.1f - 1.0e-5f);
	}

	// Karis compression is an exact inverse (relative error < 1e-4 across [0, 1000] HDR) and it
	// bounds a bright outlier: averaging 1000 nits with 0.1 nits in the compressed domain lands near
	// 1.2 instead of the 500 a linear average would produce.
	{
		const FVec3 Colors[] = {
			{ 0.0f, 0.0f, 0.0f },
			{ 0.18f, 0.18f, 0.18f },
			{ 3.0f, 100.0f, 7.0f },
			{ 1000.0f, 1000.0f, 1000.0f },
			{ 1000.0f, 0.1f, 500.0f },
		};
		for (const FVec3& Color : Colors)
		{
			const FVec3 RoundTrip = PostProcessTaaUntonemapKaris(PostProcessTaaTonemapKaris(Color));
			const auto  CheckChannel = [&Context](float Actual, float Expected)
			{
				const float Scale = (std::max)(std::fabs(Expected), 1.0f);
				MAHO_TEST_CHECK_MSG(Context, std::fabs(Actual - Expected) <= 1.0e-4f * Scale,
					"the reversible Karis round trip must preserve every channel");
			};
			CheckChannel(RoundTrip.X, Color.X);
			CheckChannel(RoundTrip.Y, Color.Y);
			CheckChannel(RoundTrip.Z, Color.Z);
		}

		const FVec3 Dark{ 0.1f, 0.1f, 0.1f };
		const FVec3 Bright{ 1000.0f, 1000.0f, 1000.0f };
		const FVec3 MappedAverage{
			(PostProcessTaaTonemapKaris(Dark).X + PostProcessTaaTonemapKaris(Bright).X) * 0.5f,
			(PostProcessTaaTonemapKaris(Dark).Y + PostProcessTaaTonemapKaris(Bright).Y) * 0.5f,
			(PostProcessTaaTonemapKaris(Dark).Z + PostProcessTaaTonemapKaris(Bright).Z) * 0.5f };
		const FVec3 Mixed = PostProcessTaaUntonemapKaris(MappedAverage);
		MAHO_TEST_CHECK_MSG(Context, Mixed.X < 10.0f && Mixed.X > Dark.X,
			"the Karis compression must bound a 1000-nit outlier rather than letting it dominate");
		MAHO_TEST_CHECK(Context, PostProcessTaaHdrWeight(Bright) < PostProcessTaaHdrWeight(Dark));
	}
	Fixture.Stop();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The GPU half
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief IEEE-754 binary16 conversion for the test's own uploaded / readback pixels.
///
/// The test only encodes/decodes non-negative values in the normal range used below; the subnormal and
/// special paths are still handled so a failed assertion cannot turn into an unrelated bit pattern.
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
		// Subnormal: the float's value in units of 2^-24, rounded to the nearest integer.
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

struct FGpuFixture
{
	FEngineRuntime       Runtime;
	IRHI*                Rhi = nullptr;
	IRenderService*      Render = nullptr;
	IPostProcessService* Post = nullptr;
	FRHITextureHandle    Scene{};
	FRHITextureHandle    Depth{};
	FRHITextureHandle    Ldr{};
	FRHIBufferHandle     ReadBuffer{};
	std::uint32_t        Width = 0;
	std::uint32_t        Height = 0;
	std::uint32_t        SlotCursor = 0;
	bool                 bLdrInitialized = false;
	std::string          Error;

	bool Start(::Maho::Test::FCaseContext& Context, std::uint32_t InWidth, std::uint32_t InHeight,
		const FPostProcessParams& Params)
	{
		Width  = InWidth;
		Height = InHeight;
		FEngineConfig Config;
		Config.NumWorkers     = 2;
		Config.FramesInFlight = 2;
		Config.StartupModules = { "Paths", "Config", "Log", "Platform", "ShaderProgram", "RHI",
			"Render", "PostProcess" };
		if (!Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config))
		{
			return false;
		}
		Rhi    = GetRHI();
		Render = GetRenderService();
		Post   = GetService<IPostProcessService>();
		auto* Pool    = Runtime.GetWorkerPool();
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
		PConfig.InitialWidth  = InWidth;
		PConfig.InitialHeight = InHeight;
		PConfig.Params        = Params;
		if (!Post->Initialize(PConfig))
		{
			return false;
		}

		FRHITextureDesc SceneDesc{};
		SceneDesc.Width     = Width;
		SceneDesc.Height    = Height;
		SceneDesc.MipLevels = 1;
		SceneDesc.Format    = ERHIFormat::R16G16B16A16_SFloat;
		SceneDesc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
		SceneDesc.DebugName = "PostProcessTaaTest.Scene";
		Scene = Rhi->CreateTexture(SceneDesc);
		if (!Scene.IsValid())
		{
			return false;
		}

		FRHITextureDesc DepthDesc{};
		DepthDesc.Width     = Width;
		DepthDesc.Height    = Height;
		DepthDesc.MipLevels = 1;
		DepthDesc.Format    = ERHIFormat::R32_SFloat;
		DepthDesc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
		DepthDesc.DebugName = "PostProcessTaaTest.Depth";
		Depth = Rhi->CreateTexture(DepthDesc);
		if (!Depth.IsValid())
		{
			return false;
		}

		FRHITextureDesc LdrDesc{};
		LdrDesc.Width     = Width;
		LdrDesc.Height    = Height;
		LdrDesc.MipLevels = 1;
		LdrDesc.Format    = ERHIFormat::R8G8B8A8_UNorm;
		LdrDesc.Usage     = ERHITextureUsage::ColorAttachment;
		LdrDesc.DebugName = "PostProcessTaaTest.Ldr";
		Ldr = Rhi->CreateTexture(LdrDesc);
		if (!Ldr.IsValid())
		{
			return false;
		}

		FRHIBufferDesc ReadDesc{};
		ReadDesc.SizeBytes = static_cast<std::uint64_t>(Width) * static_cast<std::uint64_t>(Height) * 8u;
		ReadDesc.Usage     = ERHIBufferUsage::TransferDst;
		ReadDesc.Memory    = ERHIMemoryUsage::GpuToCpu;
		ReadDesc.DebugName = "PostProcessTaaTest.Readback";
		ReadBuffer = Rhi->CreateBuffer(ReadDesc);
		return ReadBuffer.IsValid();
	}

	[[nodiscard]] bool RunFrame(const FPostProcessFrameDesc& InDesc,
		std::span<const FVec3> Colors, std::span<const float> Depths,
		std::vector<FVec3>& OutHistory)
	{
		if (!UploadColor(*Rhi, Scene, Width, Height, Colors)
			|| !UploadDepth(*Rhi, Depth, Width, Height, Depths))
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
		Desc.SceneColor  = Scene;
		Desc.LdrColor    = Ldr;
		Desc.LdrFormat   = ERHIFormat::R8G8B8A8_UNorm;
		Desc.DepthTexture = Depth;
		Desc.Width       = Width;
		Desc.Height      = Height;
		if (!Post->RecordPostProcess(*Rhi, *List, Desc))
		{
			List->FailRecording();
			List->End();
			return false;
		}
		const FRHITextureHandle History = Post->GetTaaColorTexture();
		if (!History.IsValid())
		{
			List->FailRecording();
			List->End();
			return false;
		}
		List->TransitionTexture(History, ERHITextureState::ShaderRead,
			ERHITextureState::TransferSrc);
		List->CopyTextureToBuffer(History, ReadBuffer);
		List->TransitionTexture(History, ERHITextureState::TransferSrc,
			ERHITextureState::ShaderRead);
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
		std::vector<std::byte> Bytes(static_cast<std::size_t>(Width)
			* static_cast<std::size_t>(Height) * 8u);
		if (!Rhi->ReadbackBuffer(ReadBuffer, std::as_writable_bytes(std::span(Bytes))))
		{
			return false;
		}
		OutHistory = DecodeHistory(Bytes, Width, Height);
		return true;
	}

	void Stop(::Maho::Test::FCaseContext& Context)
	{
		if (Rhi != nullptr)
		{
			for (const FRHITextureHandle Texture : { Scene, Depth, Ldr })
			{
				if (Texture.IsValid())
				{
					Rhi->DestroyTexture(Texture);
				}
			}
			if (ReadBuffer.IsValid())
			{
				Rhi->DestroyBuffer(ReadBuffer);
			}
		}
		Scene = {};
		Depth = {};
		Ldr = {};
		ReadBuffer = {};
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

[[nodiscard]] FVec3 PixelAt(const std::vector<FVec3>& Pixels, std::uint32_t Width,
	std::uint32_t X, std::uint32_t Y)
{
	return Pixels[(static_cast<std::size_t>(Y) * static_cast<std::size_t>(Width)) + X];
}

void FillEdgeScene(std::uint32_t Frame, std::uint32_t Width, std::uint32_t Height,
	std::vector<FVec3>& Colors, std::vector<float>& Depths)
{
	// A 1px vertical foreground strip. The two alternating positions are the "foreground hit" and
	// "background miss" of a sub-pixel-contoured edge under the eight jitter phases.
	const std::uint32_t Strip = ((Frame & 1u) == 0u) ? 16u : 17u;
	for (std::uint32_t Y = 0; Y < Height; ++Y)
	{
		for (std::uint32_t X = 0; X < Width; ++X)
		{
			const std::size_t Index = (static_cast<std::size_t>(Y) * Width) + X;
			const bool bForeground = (X == Strip);
			Colors[Index] = bForeground ? FVec3{ 1.0f, 1.0f, 1.0f }
										: FVec3{ 0.1f, 0.1f, 0.1f };
			Depths[Index] = bForeground ? 0.9f : 0.0f;
		}
	}
}

void FillCheckerScene(bool bInverted, std::uint32_t Width, std::uint32_t Height,
	std::vector<FVec3>& Colors, std::vector<float>& Depths)
{
	for (std::uint32_t Y = 0; Y < Height; ++Y)
	{
		for (std::uint32_t X = 0; X < Width; ++X)
		{
			const std::size_t Index = (static_cast<std::size_t>(Y) * Width) + X;
			const bool bEven = (((X + Y) & 1u) == 0u);
			const bool bHigh = bInverted ? bEven : !bEven;
			Colors[Index] = bHigh ? FVec3{ 0.9f, 0.9f, 0.9f } : FVec3{ 0.2f, 0.2f, 0.2f };
			Depths[Index] = 0.5f;
		}
	}
}

// ── 4) Real device: edge convergence, first-frame reset, multi-ViewId isolation, 0 leaks ────────

void GpuEdgeConvergenceAndMultiView(::Maho::Test::FCaseContext& Context)
{
	constexpr std::uint32_t Width  = 32u;
	constexpr std::uint32_t Height = 32u;

	FPostProcessParams Params;
	Params.bEnableBloom      = false;
	Params.bEnableFxaa       = false;
	Params.bAutoExposure     = false;
	Params.AntiAliasingType  = EAntiAliasingType::Taa;
	Params.Taa.bEnabled      = true;
	Params.Taa.bResetHistory = false;

	FGpuFixture Fixture;
	MAHO_TEST_REQUIRE_MSG(Context, Fixture.Start(Context, Width, Height, Params), Fixture.Error);
	IPostProcessService& Post = *Fixture.Post;

	const FMat4 Projection      = MakeProjectionFor(1.0f);
	const FMat4 CurrInvViewProj = PostProcessInvertMatrix(Projection);
	const FMat4 PrevViewProj    = Projection;
	const std::uint32_t PixelCount = Width * Height;
	std::vector<FVec3>  Colors(static_cast<std::size_t>(PixelCount));
	std::vector<float>  Depths(static_cast<std::size_t>(PixelCount));
	std::vector<FVec3>  History;

	// ── (a) 1px edge convergence over 8 Halton phases, static camera ────────────────────────────
	FVec2 PrevJitter{ 0.0f, 0.0f };
	for (std::uint32_t Frame = 0; Frame < 8u; ++Frame)
	{
		FillEdgeScene(Frame, Width, Height, Colors, Depths);
		FPostProcessFrameDesc Desc{};
		Desc.CurrInvViewProj  = CurrInvViewProj;
		Desc.PrevViewProj     = PrevViewProj;
		Desc.JitterPixels     = PostProcessHaltonJitter(Frame, 8u, Width, Height);
		Desc.PrevJitterPixels = PrevJitter;
		Desc.HistoryViewId    = 0u;
		MAHO_TEST_REQUIRE_MSG(Context, Fixture.RunFrame(Desc, Colors, Depths, History),
			"the TAA resolve frame failed");
		if (Frame == 0u)
		{
			// The reset frame must publish the CURRENT image verbatim -- not a blend with an
			// uninitialised history (the historical `AcquireParamBlocks` reset-passing bug).
			MAHO_TEST_CHECK(Context,
				Nearly(PixelAt(History, Width, 4u, 8u).X, 0.1f, 2.0e-3f));
			MAHO_TEST_CHECK(Context,
				Nearly(PixelAt(History, Width, 16u, 8u).X, 1.0f, 2.0e-3f));
		}
		PrevJitter = Desc.JitterPixels;
	}
	// Frame 7 put the 1px strip at column 17, so column 16 is the `Depth == 0` background pixel
	// touching it. Depth dilation must have accumulated the foreground samples here; the old
	// `Depth == 0` early-out rewrote this to 0.1 on the final frame.
	const FVec3 Edge = PixelAt(History, Width, 16u, 8u);
	MAHO_TEST_CHECK_MSG(Context, Edge.X > 0.25f && Edge.X < 0.95f,
		"the 1px foreground/background edge must converge to an intermediate value");
	const FVec3 Sky = PixelAt(History, Width, 4u, 8u);
	MAHO_TEST_CHECK_MSG(Context, Nearly(Sky.X, 0.1f, 2.0e-3f) && Nearly(Sky.Y, 0.1f, 2.0e-3f)
			&& Nearly(Sky.Z, 0.1f, 2.0e-3f),
		"a flat background region must not drift or lose brightness over 8 frames");
	FPostProcessStats Stats = Post.GetStats();
	MAHO_TEST_CHECK_MSG(Context, Stats.TaaPasses == 8u && Stats.TaaHistoryResets == 1u,
		"8 TAA frames for one view must reset exactly once");

	// ── (b) two HistoryViewIds must keep independent ping-pong histories ────────────────────────
	const auto RunChecker = [&](std::uint32_t ViewId, bool bInverted, bool bReset,
		std::uint32_t JitterFrame, std::vector<FVec3>& OutHistory) -> bool
	{
		FillCheckerScene(bInverted, Width, Height, Colors, Depths);
		FPostProcessFrameDesc Desc{};
		Desc.CurrInvViewProj   = CurrInvViewProj;
		Desc.PrevViewProj      = PrevViewProj;
		Desc.JitterPixels      = PostProcessHaltonJitter(JitterFrame, 8u, Width, Height);
		Desc.PrevJitterPixels  = { 0.0f, 0.0f };
		Desc.HistoryViewId     = ViewId;
		Desc.bResetTaaHistory  = bReset;
		return Fixture.RunFrame(Desc, Colors, Depths, OutHistory);
	};

	// View 0 is reset to a known checkerboard and warmed for 8 frames (all valid TAA history).
	for (std::uint32_t Frame = 0; Frame < 8u; ++Frame)
	{
		MAHO_TEST_REQUIRE_MSG(Context, RunChecker(0u, false, Frame == 0u, 100u + Frame, History),
			"the view-0 warm-up frame failed");
	}
	const FVec3 View0Before = PixelAt(History, Width, 8u, 8u);
	const FRHITextureHandle View0Texture = Post.GetTaaColorTexture();
	MAHO_TEST_CHECK_MSG(Context, Nearly(View0Before.X, 0.2f, 5.0e-3f),
		"view 0's static checkerboard must be stable");

	// View 1 is a brand new slot: its very first frame must reset to ITS OWN current image.
	for (std::uint32_t Frame = 0; Frame < 8u; ++Frame)
	{
		MAHO_TEST_REQUIRE_MSG(Context, RunChecker(1u, true, false, 200u + Frame, History),
			"the view-1 warm-up frame failed");
		if (Frame == 0u)
		{
			MAHO_TEST_CHECK_MSG(Context, Nearly(PixelAt(History, Width, 8u, 8u).X, 0.9f, 5.0e-3f),
				"the first frame of a new HistoryViewId must reset instead of sampling another view");
		}
	}
	const FVec3 View1Before = PixelAt(History, Width, 8u, 8u);
	const FRHITextureHandle View1Texture = Post.GetTaaColorTexture();
	MAHO_TEST_CHECK(Context, View1Texture != View0Texture);
	MAHO_TEST_CHECK_MSG(Context, Nearly(View1Before.X, 0.9f, 5.0e-3f),
		"view 1's static checkerboard must be stable");

	// Back to view 0: with per-ViewId slots this frame still sees view 0's own checkerboard; a shared
	// history would sample view 1's 0.9 and the variance box (which includes both values) would let it
	// survive.
	MAHO_TEST_REQUIRE_MSG(Context, RunChecker(0u, false, false, 300u, History),
		"the view-0 isolation frame failed");
	const FVec3 View0After = PixelAt(History, Width, 8u, 8u);
	MAHO_TEST_CHECK_MSG(Context,
		std::fabs(View0After.X - View0Before.X) < 2.0e-2f && View0After.X < 0.35f,
		"view 0 must not sample view 1's history (HistoryViewId isolation)");

	Stats = Post.GetStats();
	MAHO_TEST_CHECK_MSG(Context, Stats.TaaPasses == 25u && Stats.TaaHistoryResets == 3u,
		"25 TAA frames across two views must reset once per view plus view 0's explicit reset");

	Fixture.Stop(Context);
}

} // namespace

MAHO_TEST_CASE("PostProcess.TaaStaticReprojectionZeroMotion", StaticReprojectionZeroMotion)
MAHO_TEST_CASE("PostProcess.TaaMotionReprojectionAnalytic", MotionReprojectionAnalytic)
MAHO_TEST_CASE("PostProcess.TaaHaltonAndVarianceClip", HaltonVarianceClipAndKaris)
MAHO_TEST_CASE("PostProcess.TaaGpuEdgeConvergenceAndMultiView", GpuEdgeConvergenceAndMultiView)
