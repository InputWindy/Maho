/// @file
/// @brief Wave 1B real-device contracts for per-pixel motion vectors and dynamic TAA / TSR.
///
/// `GpuScene.MotionVectorCameraAndMovingObject` drives the complete published GPU scene chain
/// (`IScene` -> `IVertexFactory` -> `IDepthRaster` -> `IMotionVectorExport`) on the headless Vulkan
/// device and reads the rg16f velocity texture back: a static frame publishes zero, a moving camera
/// publishes the analytic `PrevUv - UnjitteredUv` for every covered pixel and the far-plane
/// reprojection for the sky, a moved instance (`PrevTransform != CurrentTransform`) publishes its
/// world-space motion and then returns to zero on the next still frame, a camera cut publishes zero,
/// and a wrong format / invalid output is rejected.
///
/// `PostProcess.TaaDynamicAntiGhostingAndDisocclusion` boots the real `PostProcess` service and
/// uploads an `R16G16_SFloat` velocity texture, covering the same scenarios in BOTH TAA and TSR
/// modes: a translating camera with static objects (no ghost), a moving block with 3x3 depth
/// velocity dilation (old positions return to the background), an abrupt disocclusion (the revealed
/// background is not contaminated by the old history), and the 8-phase Halton zero-velocity edge
/// convergence with exact module stats.
#include "TestFramework.h"
#include "PlayerTestProcess.h"
#include "DepthRasterDevice.h"
#include "RasterSheet.h"

#include <GpuScene/IMotionVectorExport.h>
#include <PostProcess/IPostProcess.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <Runtime/EngineRuntime.h>
#include <Shader/IShaderProgramLibrary.h>
#include <ShaderRevision.generated.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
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
using namespace Maho::GpuScene;
using namespace Maho::Test::PlayerProcess;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Shared IEEE-754 binary16 helpers (the test's own upload / readback codec)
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

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) GpuScene: full scene -> vertex factory -> depth raster -> motion-vector export chain
// ══════════════════════════════════════════════════════════════════════════════════════════════════

namespace Depth = Maho::Test::DepthDevice;
namespace Sheet = Maho::Test::RasterSheet;

constexpr U32 KMotionWidth = 17u;
constexpr U32 KMotionHeight = 17u;
constexpr U32 KMotionPixels = KMotionWidth * KMotionHeight;

/// The camera's finite far plane is pushed far enough that the visibility "sky" texels behave like
/// the infinite far plane the contract describes (a camera translation moves them by ~1e-7 UV).
constexpr float KMotionFar = 1.0e6f;

struct FPose
{
	FVec3 Position{};
	FVec3 Euler{};
	FVec3 Scale{1.0f, 1.0f, 1.0f};
};

[[nodiscard]] FView MakeMotionView(const FVec3& Position, const FVec3& Target, const FVec2& Jitter)
{
	return FView{ 91u, 0u, Position, Target, KPi * 0.5f, 1.0f, KMotionFar, KMotionWidth,
		KMotionHeight, 0.0f, Jitter };
}

[[nodiscard]] FMat4 MotionViewProj(const FView& View)
{
	FMat4 Rotation, Projection;
	if (!View.Matrices(Rotation, Projection))
	{
		return FMat4::Identity();
	}
	return Projection * FMat4::LookAt(View.Position, View.Target, FVec3{ 0.0f, 1.0f, 0.0f });
}

[[nodiscard]] FVec3 MotionUnproject(const FMat4& InvViewProj, const FVec2& Uv, float Depth)
{
	const FVec4 Clip = InvViewProj * FVec4{ (Uv.X * 2.0f) - 1.0f, (Uv.Y * 2.0f) - 1.0f, Depth, 1.0f };
	const float W = std::fabs(Clip.W) < 1.0e-8f ? 1.0f : Clip.W;
	return FVec3{ Clip.X / W, Clip.Y / W, Clip.Z / W };
}

/// The current transform is `T * R * S`: recover the local point and move it through the previous
/// transform. (A pure translation and a pure rotation are both covered by this generic oracle.)
[[nodiscard]] FVec3 MotionPreviousWorld(const FPose& Previous, const FPose& Current, const FVec3& World)
{
	const FMat4 RotationCurrent = FMat4::MakeTRS(FVec3{}, Current.Euler, FVec3{ 1.0f, 1.0f, 1.0f });
	const FMat4 RotationPrevious = FMat4::MakeTRS(FVec3{}, Previous.Euler, FVec3{ 1.0f, 1.0f, 1.0f });
	const FVec3 Relative = World - Current.Position;
	// `R^T * Relative`: the rotation is orthonormal, so its inverse is its transpose.
	const FVec3 Unrotated{
		(RotationCurrent.At(0, 0) * Relative.X) + (RotationCurrent.At(0, 1) * Relative.Y)
			+ (RotationCurrent.At(0, 2) * Relative.Z),
		(RotationCurrent.At(1, 0) * Relative.X) + (RotationCurrent.At(1, 1) * Relative.Y)
			+ (RotationCurrent.At(1, 2) * Relative.Z),
		(RotationCurrent.At(2, 0) * Relative.X) + (RotationCurrent.At(2, 1) * Relative.Y)
			+ (RotationCurrent.At(2, 2) * Relative.Z) };
	const FVec3 Local{ Unrotated.X / Current.Scale.X, Unrotated.Y / Current.Scale.Y,
		Unrotated.Z / Current.Scale.Z };
	const FVec4 Scaled = RotationPrevious * FVec4{ Local.X * Previous.Scale.X,
		Local.Y * Previous.Scale.Y, Local.Z * Previous.Scale.Z, 0.0f };
	return Previous.Position + FVec3{ Scaled.X, Scaled.Y, Scaled.Z };
}

struct FMotionEvaluation
{
	U32 Covered{};
	U32 Background{};
	float MaxCoveredError{};
	float MaxBackgroundError{};
	float MaxCoveredMagnitude{};
	float MaxBackgroundMagnitude{};
};

/// Independent CPU oracle for one exported frame: covered pixels use the winning instance's
/// current -> previous transform (only when that instance actually moved this publication) and
/// the camera's previous view-projection; background pixels use the homogeneous far point.
[[nodiscard]] FMotionEvaluation EvaluateMotion(const FView& View, const FMat4& PreviousViewProj,
	bool bMovedInstance, const FPose& PreviousPose, const FPose& CurrentPose, const FVec2& Jitter,
	const std::vector<U32>& Depth, const std::vector<std::uint16_t>& Velocity)
{
	FMotionEvaluation Result;
	const FMat4 CurrentInv = PostProcessInvertMatrix(MotionViewProj(View));
	const auto ComponentError = [](const FVec2& A, const FVec2& B)
	{
		return (std::max)(std::fabs(A.X - B.X), std::fabs(A.Y - B.Y));
	};
	for (U32 Y = 0; Y < KMotionHeight; ++Y)
	{
		for (U32 X = 0; X < KMotionWidth; ++X)
		{
			const U32 Index = (Y * KMotionWidth) + X;
			const FVec2 Uv{ (static_cast<float>(X) + 0.5f) / static_cast<float>(KMotionWidth),
				(static_cast<float>(Y) + 0.5f) / static_cast<float>(KMotionHeight) };
			const FVec2 Unjittered{ Uv.X - (Jitter.X / static_cast<float>(KMotionWidth)),
				Uv.Y - (Jitter.Y / static_cast<float>(KMotionHeight)) };
			const FVec2 Actual{ HalfToFloat(Velocity[Index * 2u]),
				HalfToFloat(Velocity[(Index * 2u) + 1u]) };
			FVec2 Expected{ 0.0f, 0.0f };
			// `FDepthResult::Depth` stores float bits + 1 for a covered pixel and 0 for background.
			if (Depth[Index] != 0u)
			{
				++Result.Covered;
				const float UnitDepth = std::bit_cast<float>(Depth[Index] - 1u);
				const FVec3 World = MotionUnproject(CurrentInv, Unjittered, UnitDepth);
				FVec3 PreviousWorld = World;
				if (bMovedInstance && World.X > 0.0f)
				{
					PreviousWorld = MotionPreviousWorld(PreviousPose, CurrentPose, World);
				}
				const FVec4 PreviousClip = PreviousViewProj
					* FVec4{ PreviousWorld.X, PreviousWorld.Y, PreviousWorld.Z, 1.0f };
				if (std::fabs(PreviousClip.W) > 1.0e-8f)
				{
					const FVec2 PreviousUv{ ((PreviousClip.X / PreviousClip.W) * 0.5f) + 0.5f,
						((PreviousClip.Y / PreviousClip.W) * 0.5f) + 0.5f };
					Expected = PreviousUv - Unjittered;
				}
				Result.MaxCoveredError = (std::max)(Result.MaxCoveredError,
					ComponentError(Actual, Expected));
				Result.MaxCoveredMagnitude = (std::max)(Result.MaxCoveredMagnitude, Expected.Length());
			}
			else
			{
				++Result.Background;
				const FVec4 FarPoint = CurrentInv * FVec4{ (Unjittered.X * 2.0f) - 1.0f,
					(Unjittered.Y * 2.0f) - 1.0f, 0.0f, 1.0f };
				const FVec4 PreviousClip = PreviousViewProj * FarPoint;
				if (std::fabs(PreviousClip.W) > 1.0e-8f)
				{
					const FVec2 PreviousUv{ ((PreviousClip.X / PreviousClip.W) * 0.5f) + 0.5f,
						((PreviousClip.Y / PreviousClip.W) * 0.5f) + 0.5f };
					Expected = PreviousUv - Unjittered;
				}
				Result.MaxBackgroundError = (std::max)(Result.MaxBackgroundError,
					ComponentError(Actual, Expected));
				Result.MaxBackgroundMagnitude = (std::max)(Result.MaxBackgroundMagnitude,
					Expected.Length());
			}
		}
	}
	return Result;
}

[[nodiscard]] float MaxVelocityMagnitude(const std::vector<std::uint16_t>& Velocity)
{
	float Maximum = 0.0f;
	for (U32 Index = 0; Index < KMotionPixels; ++Index)
	{
		const float X = HalfToFloat(Velocity[Index * 2u]);
		const float Y = HalfToFloat(Velocity[(Index * 2u) + 1u]);
		Maximum = (std::max)(Maximum, std::sqrt((X * X) + (Y * Y)));
	}
	return Maximum;
}

[[nodiscard]] FChange MakeSceneChange(U32 Instance, const FPose& Pose)
{
	FChange Change;
	Change.EntityIndex = Instance + 1u;
	Change.EntityGeneration = 7u;
	Change.Instance = Instance;
	Change.BindingSet = static_cast<U32>(Sheet::Opaque);
	Change.Position = Pose.Position;
	Change.RotationEuler = Pose.Euler;
	Change.Scale = Pose.Scale;
	return Change;
}

void MotionVectorCameraAndMovingObject(Test::FCaseContext& Context)
{
	Depth::FFixture F;
	F.MaxPixels = KMotionPixels;
	MAHO_TEST_REQUIRE_MSG(Context, F.Start(Context), F.Error);

	auto* Gpu = GetService<IGpuScene>();
	MAHO_TEST_REQUIRE(Context, Gpu != nullptr);
	auto Export = Gpu->CreateMotionVectorExport();
	MAHO_TEST_REQUIRE(Context, Export != nullptr);

	// (e) A wrong velocity format is rejected before any pipeline is built.
	FMotionVectorDesc WrongFormat;
	WrongFormat.VelocityFormat = ERHIFormat::R8G8B8A8_UNorm;
	std::string Error;
	MAHO_TEST_CHECK(Context, !Export->Initialize(WrongFormat, Error));
	MAHO_TEST_CHECK(Context, !Error.empty());
	MAHO_TEST_REQUIRE_MSG(Context, Export->Initialize(Error), Error);
	// A second Initialize is a clean refusal, not a second pipeline leak.
	std::string SecondError;
	MAHO_TEST_CHECK(Context, !Export->Initialize(SecondError));
	MAHO_TEST_CHECK(Context, !SecondError.empty());

	FRHIBufferDesc ReadDesc{};
	ReadDesc.SizeBytes = static_cast<std::uint64_t>(KMotionPixels) * 4u;
	ReadDesc.Usage = ERHIBufferUsage::TransferDst;
	ReadDesc.Memory = ERHIMemoryUsage::GpuToCpu;
	ReadDesc.DebugName = "MotionVector.Readback";
	const FRHIBufferHandle ReadBuffer = F.Rhi->CreateBuffer(ReadDesc);
	MAHO_TEST_REQUIRE(Context, ReadBuffer.IsValid());

	const FView ViewC0 = MakeMotionView(FVec3{ 0.0f, 0.0f, 2.0f }, FVec3{ 0.0f, 0.0f, 0.0f },
		FVec2{ 0.0f, 0.0f });
	const FView ViewC1 = MakeMotionView(FVec3{ 0.5f, 0.0f, 2.0f }, FVec3{ 0.5f, 0.0f, 0.0f },
		FVec2{ 0.0f, 0.0f });
	const FView ViewC2 = MakeMotionView(FVec3{ 0.5f, 0.0f, 2.0f }, FVec3{ 0.9f, 0.0f, 0.0f },
		FVec2{ 0.0f, 0.0f });
	const FView ViewJitter = MakeMotionView(FVec3{ 0.0f, 0.0f, 2.0f }, FVec3{ 0.0f, 0.0f, 0.0f },
		FVec2{ 0.37f, -0.21f });

	const FPose StaticPose{ FVec3{ -0.8f, 0.0f, 0.0f }, FVec3{ 0.0f, 0.0f, 0.0f },
		FVec3{ 0.6f, 0.6f, 1.0f } };
	const FPose Move0{ FVec3{ 0.8f, 0.0f, 0.0f }, FVec3{ 0.0f, 0.0f, 0.0f },
		FVec3{ 0.6f, 0.6f, 1.0f } };
	const FPose Move1{ FVec3{ 1.0f, 0.0f, 0.0f }, FVec3{ 0.0f, 0.0f, 0.0f },
		FVec3{ 0.6f, 0.6f, 1.0f } };
	const FPose Move2{ FVec3{ 1.0f, 0.0f, 0.0f }, FVec3{ 0.0f, 0.0f, 0.3f },
		FVec3{ 0.6f, 0.6f, 1.0f } };

	const FBatch Rebuild{ Sheet::Session, true,
		{ MakeSceneChange(0u, StaticPose), MakeSceneChange(1u, Move0) } };
	const FBatch MoveTranslate{ Sheet::Session, false, { MakeSceneChange(1u, Move1) } };
	const FBatch MoveRotate{ Sheet::Session, false, { MakeSceneChange(1u, Move2) } };
	const FBatch Still{ Sheet::Session, false, {} };

	std::vector<std::uint16_t> VelocityWords(static_cast<std::size_t>(KMotionPixels) * 2u);
	bool bProbeInvalid = false;
	bool bInvalidFormatRejected = false;
	bool bInvalidHandleRejected = false;
	std::string InvalidFormatError;
	std::string InvalidHandleError;
	std::string RecordError;
	FMotionVectorCamera MotionCamera{};

	F.ConsumerPlan.Buffers = 1u;  // the transient parameter buffer of MotionVectorPlan()
	F.ConsumerPlan.Textures = 1u; // the velocity transient target
	F.ConsumerPlan.Passes = 2u;   // motion-vector export + the readback copy
	F.AfterDepth = [&](IRDGBuilder& Graph, std::size_t, const FView& View, const FDepthFrame& Depth,
		bool) -> bool
	{
		if (bProbeInvalid)
		{
			// (e) Record must refuse a wrong-format target and an invalid target handle without
			//     adding a pass or dereferencing the handle. The graph is then failed cleanly.
			FRHITextureDesc BadDesc{};
			BadDesc.Width = View.Width;
			BadDesc.Height = View.Height;
			BadDesc.MipLevels = 1;
			BadDesc.Format = ERHIFormat::R16G16B16A16_SFloat;
			BadDesc.Usage = ERHITextureUsage::Storage | ERHITextureUsage::TransferSrc;
			BadDesc.DebugName = "MotionVector.WrongFormat";
			const FRDGTextureHandle BadTexture = Graph.CreateTransientTexture(BadDesc);
			if (!BadTexture.IsValid())
			{
				return false;
			}
			bInvalidFormatRejected = !Export->Record(Graph, View, F.Frame.Scene, F.Frame.Vertices,
				Depth, MotionCamera, BadTexture, InvalidFormatError);
			bInvalidHandleRejected = !Export->Record(Graph, View, F.Frame.Scene, F.Frame.Vertices,
				Depth, MotionCamera, FRDGTextureHandle{}, InvalidHandleError);
			return false;
		}

		FRHITextureDesc VelocityDesc{};
		VelocityDesc.Width = View.Width;
		VelocityDesc.Height = View.Height;
		VelocityDesc.MipLevels = 1;
		VelocityDesc.Format = ERHIFormat::R16G16_SFloat;
		VelocityDesc.Usage = ERHITextureUsage::Storage | ERHITextureUsage::TransferSrc;
		VelocityDesc.DebugName = "MotionVector.Output";
		const FRDGTextureHandle Velocity = Graph.CreateTransientTexture(VelocityDesc);
		if (!Velocity.IsValid())
		{
			return false;
		}
		if (!Export->Record(Graph, View, F.Frame.Scene, F.Frame.Vertices, Depth, MotionCamera,
			Velocity, RecordError))
		{
			return false;
		}
		const FRDGBufferHandle Target = Graph.ImportExternalBuffer("MotionVector.Readback",
			ReadBuffer, ReadDesc, ERHIBufferState::TransferDst);
		if (!Target.IsValid())
		{
			return false;
		}
		return Graph.AddPass("MotionVector.Readback",
			[=](IRDGPassBuilder& Builder) -> FRDGExecuteFn
			{
				Builder.ReadTexture(Velocity, ERHITextureState::TransferSrc);
				Builder.WriteBuffer(Target, ERHIBufferState::TransferDst);
				return [=](const FRDGPassContext& Pass)
				{
					Pass.CommandList.CopyTextureToBuffer(Pass.GetRHITexture(Velocity),
						Pass.GetRHIBuffer(Target));
				};
			}).IsValid();
	};

	const auto MotionOf = [](const FView& Current, const FView& Previous, bool bCameraCut)
	{
		FMotionVectorCamera Camera;
		Camera.CurrInvViewProj = PostProcessInvertMatrix(MotionViewProj(Current));
		Camera.PrevViewProj = MotionViewProj(Previous);
		Camera.JitterPixels = Current.JitterPixels;
		Camera.bCameraCut = bCameraCut;
		return Camera;
	};

	const auto Run = [&](const FBatch& Batch, const FView& View, const FMotionVectorCamera& Camera) -> bool
	{
		MotionCamera = Camera;
		if (!F.Submit(Batch, View))
		{
			return false;
		}
		if (!F.Finish(F.Frame, F.Depth))
		{
			return false;
		}
		return F.Rhi->ReadbackBuffer(ReadBuffer,
			std::as_writable_bytes(std::span<std::uint16_t>(VelocityWords.data(), VelocityWords.size())));
	};

	// ── Frame 0: static frame. Covered geometry AND background must both publish exactly zero. ──
	MAHO_TEST_REQUIRE_MSG(Context, Run(Rebuild, ViewC0, MotionOf(ViewC0, ViewC0, false)), F.Error);
	{
		const auto R = EvaluateMotion(ViewC0, MotionViewProj(ViewC0), false, Move0, Move0,
			ViewC0.JitterPixels, F.Pixels.Depth, VelocityWords);
		MAHO_TEST_CHECK_MSG(Context, R.Covered > 0u && R.Background > 0u,
			"the frame must contain both covered geometry and background pixels");
		MAHO_TEST_CHECK_MSG(Context, R.MaxCoveredError < 1.0e-4f,
			std::format("static frame covered velocity error {} exceeds 1e-4", R.MaxCoveredError));
		MAHO_TEST_CHECK_MSG(Context, R.MaxBackgroundError < 1.0e-4f,
			std::format("static frame background velocity error {} exceeds 1e-4",
				R.MaxBackgroundError));
	}

	// ── Frame 1: the moving instance translates (+0.2 world X); the other instance stays put. ──
	MAHO_TEST_REQUIRE_MSG(Context, Run(MoveTranslate, ViewC0, MotionOf(ViewC0, ViewC0, false)),
		F.Error);
	{
		const auto R = EvaluateMotion(ViewC0, MotionViewProj(ViewC0), true, Move0, Move1,
			ViewC0.JitterPixels, F.Pixels.Depth, VelocityWords);
		MAHO_TEST_CHECK_MSG(Context, R.Covered > 0u && R.Background > 0u,
			"the moving frame must contain both covered geometry and background pixels");
		MAHO_TEST_CHECK_MSG(Context, R.MaxCoveredMagnitude > 1.0e-2f,
			"the moved instance must produce a non-trivial velocity");
		MAHO_TEST_CHECK_MSG(Context, R.MaxCoveredError < 1.0e-3f,
			std::format("moving-instance translation velocity error {} exceeds 1e-3",
				R.MaxCoveredError));
		MAHO_TEST_CHECK_MSG(Context, R.MaxBackgroundError < 1.0e-4f,
			std::format("static-camera background velocity error {} exceeds 1e-4",
				R.MaxBackgroundError));
	}

	// ── Frame 2: the moving instance rotates (+0.3 rad Z) around its own translation. ──
	MAHO_TEST_REQUIRE_MSG(Context, Run(MoveRotate, ViewC0, MotionOf(ViewC0, ViewC0, false)), F.Error);
	{
		const auto R = EvaluateMotion(ViewC0, MotionViewProj(ViewC0), true, Move1, Move2,
			ViewC0.JitterPixels, F.Pixels.Depth, VelocityWords);
		MAHO_TEST_CHECK_MSG(Context, R.MaxCoveredMagnitude > 1.0e-2f,
			"the rotated instance must produce a non-trivial velocity");
		MAHO_TEST_CHECK_MSG(Context, R.MaxCoveredError < 1.0e-3f,
			std::format("moving-instance rotation velocity error {} exceeds 1e-3",
				R.MaxCoveredError));
		MAHO_TEST_CHECK_MSG(Context, R.MaxBackgroundError < 1.0e-4f,
			std::format("static-camera background velocity error {} exceeds 1e-4",
				R.MaxBackgroundError));
	}

	// ── Frame 3: one still publication later (the instance was not updated again) the previous
	//    transform must have collapsed back onto the current one: every velocity returns to zero. ──
	MAHO_TEST_REQUIRE_MSG(Context, Run(Still, ViewC0, MotionOf(ViewC0, ViewC0, false)), F.Error);
	{
		const auto R = EvaluateMotion(ViewC0, MotionViewProj(ViewC0), false, Move2, Move2,
			ViewC0.JitterPixels, F.Pixels.Depth, VelocityWords);
		MAHO_TEST_CHECK_MSG(Context, R.MaxCoveredError < 1.0e-4f,
			std::format("still frame covered velocity error {} exceeds 1e-4", R.MaxCoveredError));
		MAHO_TEST_CHECK_MSG(Context, R.MaxBackgroundError < 1.0e-4f,
			std::format("still frame background velocity error {} exceeds 1e-4",
				R.MaxBackgroundError));
	}

	// ── Frame 4: pure camera translation. Covered pixels reproject analytically; the far plane,
	//    which sits ~1e6 units away, is effectively at infinity and publishes ~zero. ──
	MAHO_TEST_REQUIRE_MSG(Context, Run(Still, ViewC1, MotionOf(ViewC1, ViewC0, false)), F.Error);
	{
		const auto R = EvaluateMotion(ViewC1, MotionViewProj(ViewC0), false, Move2, Move2,
			ViewC1.JitterPixels, F.Pixels.Depth, VelocityWords);
		MAHO_TEST_CHECK_MSG(Context, R.Covered > 0u && R.Background > 0u,
			"the translated-camera frame must contain both covered geometry and background pixels");
		MAHO_TEST_CHECK_MSG(Context, R.MaxCoveredMagnitude > 1.0e-2f,
			"a translated camera must produce a non-trivial covered velocity");
		MAHO_TEST_CHECK_MSG(Context, R.MaxCoveredError < 5.0e-4f,
			std::format("camera-translation covered velocity error {} exceeds 5e-4",
				R.MaxCoveredError));
		MAHO_TEST_CHECK_MSG(Context, R.MaxBackgroundMagnitude < 1.0e-4f,
			std::format("camera translation must leave the sky velocity at zero, got {}",
				R.MaxBackgroundMagnitude));
		MAHO_TEST_CHECK_MSG(Context, R.MaxBackgroundError < 1.0e-4f,
			std::format("camera-translation background velocity error {} exceeds 1e-4",
				R.MaxBackgroundError));
	}

	// ── Frame 5: pure camera rotation. Covered pixels follow the analytic reprojection and the
	//    sky now moves by its infinite-far-plane angular displacement. ──
	MAHO_TEST_REQUIRE_MSG(Context, Run(Still, ViewC2, MotionOf(ViewC2, ViewC1, false)), F.Error);
	{
		const auto R = EvaluateMotion(ViewC2, MotionViewProj(ViewC1), false, Move2, Move2,
			ViewC2.JitterPixels, F.Pixels.Depth, VelocityWords);
		MAHO_TEST_CHECK_MSG(Context, R.MaxCoveredMagnitude > 1.0e-2f,
			"a rotated camera must produce a non-trivial covered velocity");
		MAHO_TEST_CHECK_MSG(Context, R.MaxBackgroundMagnitude > 1.0e-3f,
			"a rotated camera must move the sky by a non-trivial velocity");
		MAHO_TEST_CHECK_MSG(Context, R.MaxCoveredError < 5.0e-4f,
			std::format("camera-rotation covered velocity error {} exceeds 5e-4",
				R.MaxCoveredError));
		MAHO_TEST_CHECK_MSG(Context, R.MaxBackgroundError < 5.0e-4f,
			std::format("camera-rotation sky velocity error {} exceeds 5e-4",
				R.MaxBackgroundError));
	}

	// ── Frame 6: a static camera with a non-zero sub-pixel jitter still publishes zero: the pass
	//    subtracts the jitter exactly once and the unjittered projection of an unjittered surface is
	//    itself. ──
	MAHO_TEST_REQUIRE_MSG(Context, Run(Still, ViewJitter, MotionOf(ViewJitter, ViewJitter, false)),
		F.Error);
	{
		const auto R = EvaluateMotion(ViewJitter, MotionViewProj(ViewJitter), false, Move2, Move2,
			ViewJitter.JitterPixels, F.Pixels.Depth, VelocityWords);
		MAHO_TEST_CHECK_MSG(Context, R.MaxCoveredError < 1.0e-4f,
			std::format("jittered static covered velocity error {} exceeds 1e-4", R.MaxCoveredError));
		MAHO_TEST_CHECK_MSG(Context, R.MaxBackgroundError < 1.0e-4f,
			std::format("jittered static background velocity error {} exceeds 1e-4",
				R.MaxBackgroundError));
	}

	// ── Frame 7: a camera cut publishes zero for every pixel, independent of the previous view. ──
	MAHO_TEST_REQUIRE_MSG(Context, Run(Still, ViewC1, MotionOf(ViewC1, ViewC0, true)), F.Error);
	MAHO_TEST_CHECK_MSG(Context, MaxVelocityMagnitude(VelocityWords) < 1.0e-4f,
		"a camera cut frame must publish zero velocity everywhere");

	// ── (e) Record rejects a wrong-format target and an invalid target handle. The graph is failed
	//    cleanly and a subsequent publication still recovers (and publishes zero). ──
	{
		bProbeInvalid = true;
		MAHO_TEST_CHECK(Context, !Run(Still, ViewC0, MotionOf(ViewC0, ViewC0, false)));
		bProbeInvalid = false;
		MAHO_TEST_CHECK(Context, bInvalidFormatRejected);
		MAHO_TEST_CHECK(Context, bInvalidHandleRejected);
		MAHO_TEST_CHECK(Context, !InvalidFormatError.empty());
		MAHO_TEST_CHECK(Context, !InvalidHandleError.empty());
	}
	MAHO_TEST_CHECK_MSG(Context, Run(Still, ViewC0, MotionOf(ViewC0, ViewC0, false)),
		"a rejected motion-vector frame must not poison the next publication");
	MAHO_TEST_CHECK_MSG(Context, MaxVelocityMagnitude(VelocityWords) < 1.0e-4f,
		"the recovery frame after a rejected publication must publish zero");

	MAHO_TEST_CHECK(Context, Export->Close());
	Export.reset();
	F.Rhi->DestroyBuffer(ReadBuffer);
	F.Stop(Context);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) PostProcess: dynamic TAA / TSR with a real uploaded velocity texture
// ══════════════════════════════════════════════════════════════════════════════════════════════════

[[nodiscard]] bool TemporalUploadColor(IRHI& Rhi, FRHITextureHandle Texture, U32 Width, U32 Height,
	std::span<const FVec3> Colors)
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

[[nodiscard]] bool TemporalUploadDepth(IRHI& Rhi, FRHITextureHandle Texture, U32 Width, U32 Height,
	std::span<const float> Depths)
{
	if (Depths.size() < static_cast<std::size_t>(Width) * static_cast<std::size_t>(Height))
	{
		return false;
	}
	return Rhi.UploadTexture(Texture,
		std::as_bytes(std::span<const float>(Depths.data(), Depths.size())));
}

/// Upload the R16G16_SFloat velocity buffer and leave it in `ShaderRead` for the TAA / TSR pass.
[[nodiscard]] bool TemporalUploadVelocity(IRHI& Rhi, FRHITextureHandle Texture, U32 Width,
	U32 Height, std::span<const FVec2> Velocities)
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

[[nodiscard]] std::vector<FVec3> DecodeTemporalHistory(std::span<const std::byte> Bytes,
	U32 Width, U32 Height)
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

[[nodiscard]] bool WaitForTemporalEpoch(IRHI& Rhi, std::uint64_t Epoch)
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

struct FTemporalFixture
{
	FEngineRuntime Runtime;
	IRHI* Rhi = nullptr;
	IRenderService* Render = nullptr;
	IPostProcessService* Post = nullptr;
	FRHITextureHandle Scene{};
	FRHITextureHandle Depth{};
	FRHITextureHandle Ldr{};
	FRHITextureHandle Velocity{};
	FRHIBufferHandle ReadBuffer{};
	U32 Width = 0;
	U32 Height = 0;
	U32 SlotCursor = 0;
	bool bLdrInitialized = false;
	std::string Error;

	bool Start(::Maho::Test::FCaseContext& Context, U32 InWidth, U32 InHeight,
		const FPostProcessParams& Params)
	{
		Width = InWidth;
		Height = InHeight;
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
		PConfig.InitialWidth = InWidth;
		PConfig.InitialHeight = InHeight;
		PConfig.Params = Params;
		if (!Post->Initialize(PConfig))
		{
			return false;
		}

		FRHITextureDesc SceneDesc{};
		SceneDesc.Width = Width;
		SceneDesc.Height = Height;
		SceneDesc.MipLevels = 1;
		SceneDesc.Format = ERHIFormat::R16G16B16A16_SFloat;
		SceneDesc.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
		SceneDesc.DebugName = "MotionVectorTaaTest.Scene";
		Scene = Rhi->CreateTexture(SceneDesc);
		if (!Scene.IsValid())
		{
			return false;
		}

		FRHITextureDesc DepthDesc{};
		DepthDesc.Width = Width;
		DepthDesc.Height = Height;
		DepthDesc.MipLevels = 1;
		DepthDesc.Format = ERHIFormat::R32_SFloat;
		DepthDesc.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
		DepthDesc.DebugName = "MotionVectorTaaTest.Depth";
		Depth = Rhi->CreateTexture(DepthDesc);
		if (!Depth.IsValid())
		{
			return false;
		}

		FRHITextureDesc VelocityDesc{};
		VelocityDesc.Width = Width;
		VelocityDesc.Height = Height;
		VelocityDesc.MipLevels = 1;
		VelocityDesc.Format = ERHIFormat::R16G16_SFloat;
		VelocityDesc.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
		VelocityDesc.DebugName = "MotionVectorTaaTest.Velocity";
		Velocity = Rhi->CreateTexture(VelocityDesc);
		if (!Velocity.IsValid())
		{
			return false;
		}

		FRHITextureDesc LdrDesc{};
		LdrDesc.Width = Width;
		LdrDesc.Height = Height;
		LdrDesc.MipLevels = 1;
		LdrDesc.Format = ERHIFormat::R8G8B8A8_UNorm;
		LdrDesc.Usage = ERHITextureUsage::ColorAttachment;
		LdrDesc.DebugName = "MotionVectorTaaTest.Ldr";
		Ldr = Rhi->CreateTexture(LdrDesc);
		if (!Ldr.IsValid())
		{
			return false;
		}

		FRHIBufferDesc ReadDesc{};
		ReadDesc.SizeBytes = static_cast<std::uint64_t>(Width) * static_cast<std::uint64_t>(Height)
			* 8u;
		ReadDesc.Usage = ERHIBufferUsage::TransferDst;
		ReadDesc.Memory = ERHIMemoryUsage::GpuToCpu;
		ReadDesc.DebugName = "MotionVectorTaaTest.Readback";
		ReadBuffer = Rhi->CreateBuffer(ReadDesc);
		return ReadBuffer.IsValid();
	}

	[[nodiscard]] bool RunFrame(const FPostProcessFrameDesc& InDesc, std::span<const FVec3> Colors,
		std::span<const float> Depths, std::span<const FVec2> Velocities,
		std::vector<FVec3>& OutHistory)
	{
		if (!TemporalUploadColor(*Rhi, Scene, Width, Height, Colors)
			|| !TemporalUploadDepth(*Rhi, Depth, Width, Height, Depths)
			|| !TemporalUploadVelocity(*Rhi, Velocity, Width, Height, Velocities))
		{
			return false;
		}
		const U32 Slot = SlotCursor % 2u;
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
		Desc.Width = Width;
		Desc.Height = Height;
		if (!Post->RecordPostProcess(*Rhi, *List, Desc))
		{
			List->FailRecording();
			List->End();
			return false;
		}
		const bool bTsr = Post->GetParams().AntiAliasingType == EAntiAliasingType::Tsr;
		const FRHITextureHandle History = bTsr ? Post->GetTsrColorTexture()
			: Post->GetTaaColorTexture();
		if (!History.IsValid())
		{
			List->FailRecording();
			List->End();
			return false;
		}
		List->TransitionTexture(History, ERHITextureState::ShaderRead, ERHITextureState::TransferSrc);
		List->CopyTextureToBuffer(History, ReadBuffer);
		List->TransitionTexture(History, ERHITextureState::TransferSrc, ERHITextureState::ShaderRead);
		List->End();

		const FRHICommandListHandle Handle = List->GetHandle();
		FRHIFrameReceipt Receipt{};
		if (!Rhi->SubmitFrameAndPresent(Slot, std::span<const FRHICommandListHandle>(&Handle, 1),
			{}, &Receipt))
		{
			return false;
		}
		if (!WaitForTemporalEpoch(*Rhi, Receipt.Epoch))
		{
			return false;
		}
		std::vector<std::byte> Bytes(static_cast<std::size_t>(Width)
			* static_cast<std::size_t>(Height) * 8u);
		if (!Rhi->ReadbackBuffer(ReadBuffer, std::as_writable_bytes(std::span(Bytes))))
		{
			return false;
		}
		OutHistory = DecodeTemporalHistory(Bytes, Width, Height);
		return true;
	}

	void Stop(::Maho::Test::FCaseContext& Context)
	{
		if (Rhi != nullptr)
		{
			for (const FRHITextureHandle Texture : { Scene, Depth, Ldr, Velocity })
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
		Velocity = {};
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

[[nodiscard]] FVec3 TemporalPixelAt(const std::vector<FVec3>& Pixels, U32 Width, U32 X, U32 Y)
{
	return Pixels[(static_cast<std::size_t>(Y) * Width) + X];
}

[[nodiscard]] FPostProcessParams MakeTemporalParams(EAntiAliasingType Type)
{
	FPostProcessParams Params;
	Params.bEnableBloom = false;
	Params.bEnableFxaa = false;
	Params.bAutoExposure = false;
	Params.AntiAliasingType = Type;
	Params.Taa.bEnabled = true;
	Params.Taa.bResetHistory = false;
	Params.Tsr.bEnabled = true;
	Params.Tsr.RenderScale = 1.0f;
	return Params;
}

/// One camera-motion-with-static-scene frame: the visible plane stays at view depth 2 and the
/// checker pattern is anchored in world space, so the screen image shifts by exactly 2 pixels per
/// frame when the camera translates by 0.25 world units.
[[nodiscard]] FMat4 TemporalCameraView(float X)
{
	return FMat4::LookAt(FVec3{ X, 0.0f, 2.0f }, FVec3{ X, 0.0f, 0.0f }, FVec3{ 0.0f, 1.0f, 0.0f });
}

void TaaDynamicAntiGhostingAndDisocclusion(Test::FCaseContext& Context)
{
	constexpr U32 Width = 32u;
	constexpr U32 Height = 32u;
	constexpr U32 PixelCount = Width * Height;

	FTemporalFixture Fixture;
	MAHO_TEST_REQUIRE_MSG(Context, Fixture.Start(Context, Width, Height,
		MakeTemporalParams(EAntiAliasingType::Taa)), Fixture.Error);
	IPostProcessService& Post = *Fixture.Post;

	const FMat4 Projection = FMat4::PerspectiveInfiniteReverseZ(KPi * 0.5f, 1.0f, 1.0f);
	const FMat4 StaticView = TemporalCameraView(0.0f);
	const FMat4 StaticViewProj = Projection * StaticView;
	const FMat4 StaticInvViewProj = PostProcessInvertMatrix(StaticViewProj);
	const FVec2 ZeroVelocity{ 0.0f, 0.0f };

	std::vector<FVec3> Colors(PixelCount);
	std::vector<float> Depths(PixelCount);
	std::vector<FVec2> Velocities(PixelCount);
	std::vector<FVec3> History;
	std::vector<FVec3> PreviousColors(PixelCount);

	const auto RunAndRequire = [&](const FPostProcessFrameDesc& Desc, const char* Label) -> bool
	{
		const bool Ok = Fixture.RunFrame(Desc, Colors, Depths, Velocities, History);
		if (!Ok)
		{
			Context.Report(std::format("frame failed: {}", Label));
		}
		return Ok;
	};

	// ── (a) camera motion with a static world: 6 frames, reprojection must be exact ─────────────
	{
		const U32 ViewId = 0u;
		for (U32 Frame = 0; Frame < 6u; ++Frame)
		{
			const float X = 0.25f * static_cast<float>(Frame);
			const FMat4 View = TemporalCameraView(X);
			const FMat4 ViewProj = Projection * View;
			const FMat4 InvViewProj = PostProcessInvertMatrix(ViewProj);
			const FMat4 PrevViewProj = Frame == 0u ? ViewProj
				: Projection * TemporalCameraView(0.25f * static_cast<float>(Frame - 1u));
			for (U32 Y = 0; Y < Height; ++Y)
			{
				for (U32 Xp = 0; Xp < Width; ++Xp)
				{
					const U32 Index = (Y * Width) + Xp;
					const FVec2 Uv{ (static_cast<float>(Xp) + 0.5f) / static_cast<float>(Width),
						(static_cast<float>(Y) + 0.5f) / static_cast<float>(Height) };
					const FVec3 World = MotionUnproject(InvViewProj, Uv, 0.5f);
					const float CellX = std::floor(World.X * 2.0f);
					const float CellY = std::floor(World.Y * 2.0f);
					const bool bHigh = (static_cast<int>(CellX) + static_cast<int>(CellY)) % 2 == 0;
					Colors[Index] = bHigh ? FVec3{ 0.9f, 0.9f, 0.9f } : FVec3{ 0.2f, 0.2f, 0.2f };
					Depths[Index] = 0.5f;
					Velocities[Index] = FVec2{ 2.0f / static_cast<float>(Width), 0.0f };
				}
			}
			if (Frame == 0u)
			{
				PreviousColors = Colors;
			}
			FPostProcessFrameDesc Desc{};
			Desc.CurrInvViewProj = InvViewProj;
			Desc.PrevViewProj = PrevViewProj;
			Desc.JitterPixels = FVec2{ 0.0f, 0.0f };
			Desc.PrevJitterPixels = FVec2{ 0.0f, 0.0f };
			Desc.HistoryViewId = ViewId;
			MAHO_TEST_REQUIRE_MSG(Context, RunAndRequire(Desc, "camera-motion"), "camera-motion frame");
			if (Frame == 0u)
			{
				for (U32 Index = 0; Index < PixelCount; ++Index)
				{
					MAHO_TEST_CHECK_MSG(Context,
						std::fabs(History[Index].X - Colors[Index].X) < 2.0e-2f,
						"the reset frame must publish the current image verbatim");
				}
			}
			else
			{
				U32 Changed = 0u;
				float MaxError = 0.0f;
				for (U32 Index = 0; Index < PixelCount; ++Index)
				{
					if (std::fabs(Colors[Index].X - PreviousColors[Index].X) > 2.0e-1f)
					{
						++Changed;
					}
					MaxError = (std::max)(MaxError,
						std::fabs(History[Index].X - Colors[Index].X));
				}
				MAHO_TEST_CHECK_MSG(Context, Changed > 0u,
					"the camera motion must actually move the pattern across the screen");
				MAHO_TEST_CHECK_MSG(Context, MaxError < 2.0e-2f,
					std::format("TAA camera-motion ghost: output differs from the current frame by {}",
						MaxError));
			}
			PreviousColors = Colors;
		}
	}

	// ── (b) a moving high-contrast block with static camera and the 3x3 depth velocity dilation ─
	{
		const U32 ViewId = 1u;
		for (U32 Frame = 0; Frame < 4u; ++Frame)
		{
			const U32 BlockX0 = 8u + (4u * Frame);
			const U32 BlockY0 = 13u;
			for (U32 Y = 0; Y < Height; ++Y)
			{
				for (U32 X = 0; X < Width; ++X)
				{
					const U32 Index = (Y * Width) + X;
					const bool bForeground = X >= BlockX0 && X < (BlockX0 + 6u) && Y >= BlockY0
						&& Y < (BlockY0 + 6u);
					Colors[Index] = bForeground ? FVec3{ 0.9f, 0.9f, 0.9f }
						: FVec3{ 0.1f, 0.1f, 0.1f };
					Depths[Index] = bForeground ? 0.8f : 0.0f;
					Velocities[Index] = bForeground
						? FVec2{ -4.0f / static_cast<float>(Width), 0.0f } : ZeroVelocity;
				}
			}
			FPostProcessFrameDesc Desc{};
			Desc.CurrInvViewProj = StaticInvViewProj;
			Desc.PrevViewProj = StaticViewProj;
			Desc.JitterPixels = FVec2{ 0.0f, 0.0f };
			Desc.HistoryViewId = ViewId;
			MAHO_TEST_REQUIRE_MSG(Context, RunAndRequire(Desc, "moving-block"), "moving-block frame");
			if (Frame == 0u)
			{
				continue;
			}
			const FVec3 Interior = TemporalPixelAt(History, Width, BlockX0 + 2u, BlockY0 + 2u);
			const FVec3 TrailingEdge = TemporalPixelAt(History, Width, BlockX0, BlockY0 + 2u);
			const FVec3 LeftBackground = TemporalPixelAt(History, Width, BlockX0 - 1u, BlockY0 + 2u);
			const FVec3 Revealed = TemporalPixelAt(History, Width, BlockX0 - 3u, BlockY0 + 2u);
			const FVec3 FarBackground = TemporalPixelAt(History, Width, 2u, 2u);
			MAHO_TEST_CHECK_MSG(Context, Interior.X > 0.85f,
				std::format("the moved block interior must stay foreground, got {}", Interior.X));
			MAHO_TEST_CHECK_MSG(Context, TrailingEdge.X > 0.8f,
				std::format("the block's 1px trailing edge must stay foreground, got {}",
					TrailingEdge.X));
			MAHO_TEST_CHECK_MSG(Context, LeftBackground.X < 0.5f,
				std::format("the 3x3 depth dilation must not leave a bright ghost beside the block, got {}",
					LeftBackground.X));
			MAHO_TEST_CHECK_MSG(Context, Revealed.X < 0.15f,
				std::format("the pixel the block just left must return to the background, got {}",
					Revealed.X));
			MAHO_TEST_CHECK_MSG(Context, std::fabs(FarBackground.X - 0.1f) < 2.0e-2f,
				std::format("a far flat background pixel must not drift, got {}", FarBackground.X));
		}
	}

	// ── (c) abrupt disocclusion: the centre is covered by a near 0.95 block for 4 frames, then the
	//    block moves to a corner and the revealed far 0.15 surface must appear IMMEDIATELY. ────────
	{
		const U32 ViewId = 2u;
		for (U32 Frame = 0; Frame < 5u; ++Frame)
		{
			for (U32 Y = 0; Y < Height; ++Y)
			{
				for (U32 X = 0; X < Width; ++X)
				{
					const U32 Index = (Y * Width) + X;
					bool bForeground = false;
					if (Frame < 4u)
					{
						bForeground = X >= 10u && X < 22u && Y >= 10u && Y < 22u;
					}
					else
					{
						bForeground = X >= 1u && X < 7u && Y >= 1u && Y < 7u;
					}
					Colors[Index] = bForeground ? FVec3{ 0.95f, 0.95f, 0.95f }
						: FVec3{ 0.15f, 0.15f, 0.15f };
					Depths[Index] = bForeground ? 0.9f : 0.0f;
					Velocities[Index] = ZeroVelocity;
				}
			}
			FPostProcessFrameDesc Desc{};
			Desc.CurrInvViewProj = StaticInvViewProj;
			Desc.PrevViewProj = StaticViewProj;
			Desc.JitterPixels = FVec2{ 0.0f, 0.0f };
			Desc.HistoryViewId = ViewId;
			MAHO_TEST_REQUIRE_MSG(Context, RunAndRequire(Desc, "disocclusion"), "disocclusion frame");
			const FVec3 Centre = TemporalPixelAt(History, Width, 16u, 16u);
			const FVec3 FarBackground = TemporalPixelAt(History, Width, 30u, 30u);
			if (Frame < 4u)
			{
				MAHO_TEST_CHECK_MSG(Context, Centre.X > 0.9f,
					std::format("the occluding foreground must be stable, got {}", Centre.X));
			}
			else
			{
				MAHO_TEST_CHECK_MSG(Context, Centre.X < 0.22f,
					std::format("the revealed background must not retain the old history ghost, got {}",
						Centre.X));
			}
			MAHO_TEST_CHECK_MSG(Context, std::fabs(FarBackground.X - 0.15f) < 2.0e-2f,
				std::format("an untouched far background pixel must stay 0.15, got {}",
					FarBackground.X));
		}
	}

	// ── (d) zero velocity + 8-phase Halton jitter: the 1px edge still anti-aliases, the flat
	//    background does not drift, and the pass counters are exact. ────────────────────────────
	{
		const U32 ViewId = 3u;
		FVec2 PrevJitter{ 0.0f, 0.0f };
		for (U32 Frame = 0; Frame < 8u; ++Frame)
		{
			const U32 Strip = ((Frame & 1u) == 0u) ? 16u : 17u;
			for (U32 Y = 0; Y < Height; ++Y)
			{
				for (U32 X = 0; X < Width; ++X)
				{
					const U32 Index = (Y * Width) + X;
					const bool bForeground = X == Strip;
					Colors[Index] = bForeground ? FVec3{ 1.0f, 1.0f, 1.0f }
						: FVec3{ 0.1f, 0.1f, 0.1f };
					Depths[Index] = bForeground ? 0.9f : 0.0f;
					Velocities[Index] = ZeroVelocity;
				}
			}
			FPostProcessFrameDesc Desc{};
			Desc.CurrInvViewProj = StaticInvViewProj;
			Desc.PrevViewProj = StaticViewProj;
			Desc.JitterPixels = PostProcessHaltonJitter(Frame, 8u, Width, Height);
			Desc.PrevJitterPixels = PrevJitter;
			Desc.HistoryViewId = ViewId;
			PrevJitter = Desc.JitterPixels;
			MAHO_TEST_REQUIRE_MSG(Context, RunAndRequire(Desc, "halton-edge"), "halton edge frame");
		}
		const FVec3 Edge = TemporalPixelAt(History, Width, 16u, 8u);
		const FVec3 Flat = TemporalPixelAt(History, Width, 4u, 8u);
		MAHO_TEST_CHECK_MSG(Context, Edge.X > 0.25f && Edge.X < 0.95f,
			std::format("the 1px Halton edge must converge to an intermediate value, got {}",
				Edge.X));
		MAHO_TEST_CHECK_MSG(Context, std::fabs(Flat.X - 0.1f) < 2.0e-2f
			&& std::fabs(Flat.Y - 0.1f) < 2.0e-2f && std::fabs(Flat.Z - 0.1f) < 2.0e-2f,
			std::format("the flat background must not drift over 8 phases, got {}", Flat.X));
	}

	// TAA half statistics: 6 + 4 + 5 + 8 = 23 resolves, one history reset for each of the 4 new
	// HistoryViewIds, and no TSR work at all.
	FPostProcessStats Stats = Post.GetStats();
	MAHO_TEST_CHECK_MSG(Context, Stats.TaaPasses == 23u && Stats.TaaHistoryResets == 4u,
		std::format("TAA stats must be 23 passes / 4 resets, got {} / {}", Stats.TaaPasses,
			Stats.TaaHistoryResets));
	MAHO_TEST_CHECK_MSG(Context, Stats.TsrPasses == 0u && Stats.TsrHistoryResets == 0u,
		"no TSR resolve may run while the mode is TAA");

	// ── Repeat the entire matrix in TSR mode on the same real device. ───────────────────────────
	Post.SetParams(MakeTemporalParams(EAntiAliasingType::Tsr));
	const auto RunAndRequireTsr = [&](const FPostProcessFrameDesc& Desc, const char* Label) -> bool
	{
		const bool Ok = Fixture.RunFrame(Desc, Colors, Depths, Velocities, History);
		if (!Ok)
		{
			Context.Report(std::format("frame failed: {}", Label));
		}
		return Ok;
	};

	// (a) camera motion, static world
	{
		const U32 ViewId = 0u;
		for (U32 Frame = 0; Frame < 6u; ++Frame)
		{
			const float X = 0.25f * static_cast<float>(Frame);
			const FMat4 View = TemporalCameraView(X);
			const FMat4 ViewProj = Projection * View;
			const FMat4 InvViewProj = PostProcessInvertMatrix(ViewProj);
			const FMat4 PrevViewProj = Frame == 0u ? ViewProj
				: Projection * TemporalCameraView(0.25f * static_cast<float>(Frame - 1u));
			for (U32 Y = 0; Y < Height; ++Y)
			{
				for (U32 Xp = 0; Xp < Width; ++Xp)
				{
					const U32 Index = (Y * Width) + Xp;
					const FVec2 Uv{ (static_cast<float>(Xp) + 0.5f) / static_cast<float>(Width),
						(static_cast<float>(Y) + 0.5f) / static_cast<float>(Height) };
					const FVec3 World = MotionUnproject(InvViewProj, Uv, 0.5f);
					const float CellX = std::floor(World.X * 2.0f);
					const float CellY = std::floor(World.Y * 2.0f);
					const bool bHigh = (static_cast<int>(CellX) + static_cast<int>(CellY)) % 2 == 0;
					Colors[Index] = bHigh ? FVec3{ 0.9f, 0.9f, 0.9f } : FVec3{ 0.2f, 0.2f, 0.2f };
					Depths[Index] = 0.5f;
					Velocities[Index] = FVec2{ 2.0f / static_cast<float>(Width), 0.0f };
				}
			}
			if (Frame == 0u)
			{
				PreviousColors = Colors;
			}
			FPostProcessFrameDesc Desc{};
			Desc.CurrInvViewProj = InvViewProj;
			Desc.PrevViewProj = PrevViewProj;
			Desc.JitterPixels = FVec2{ 0.0f, 0.0f };
			Desc.PrevJitterPixels = FVec2{ 0.0f, 0.0f };
			Desc.HistoryViewId = ViewId;
			MAHO_TEST_REQUIRE_MSG(Context, RunAndRequireTsr(Desc, "tsr-camera-motion"),
				"TSR camera-motion frame");
			if (Frame == 0u)
			{
				for (U32 Index = 0; Index < PixelCount; ++Index)
				{
					MAHO_TEST_CHECK_MSG(Context,
						std::fabs(History[Index].X - Colors[Index].X) < 2.0e-2f,
						"the TSR reset frame must publish the current image verbatim");
				}
			}
			else
			{
				U32 Changed = 0u;
				float MaxError = 0.0f;
				for (U32 Index = 0; Index < PixelCount; ++Index)
				{
					if (std::fabs(Colors[Index].X - PreviousColors[Index].X) > 2.0e-1f)
					{
						++Changed;
					}
					MaxError = (std::max)(MaxError,
						std::fabs(History[Index].X - Colors[Index].X));
				}
				MAHO_TEST_CHECK_MSG(Context, Changed > 0u,
					"the TSR camera motion must actually move the pattern across the screen");
				MAHO_TEST_CHECK_MSG(Context, MaxError < 2.0e-2f,
					std::format("TSR camera-motion ghost: output differs from the current frame by {}",
						MaxError));
			}
			PreviousColors = Colors;
		}
	}

	// (b) moving block + dilation
	{
		const U32 ViewId = 1u;
		for (U32 Frame = 0; Frame < 4u; ++Frame)
		{
			const U32 BlockX0 = 8u + (4u * Frame);
			const U32 BlockY0 = 13u;
			for (U32 Y = 0; Y < Height; ++Y)
			{
				for (U32 X = 0; X < Width; ++X)
				{
					const U32 Index = (Y * Width) + X;
					const bool bForeground = X >= BlockX0 && X < (BlockX0 + 6u) && Y >= BlockY0
						&& Y < (BlockY0 + 6u);
					Colors[Index] = bForeground ? FVec3{ 0.9f, 0.9f, 0.9f }
						: FVec3{ 0.1f, 0.1f, 0.1f };
					Depths[Index] = bForeground ? 0.8f : 0.0f;
					Velocities[Index] = bForeground
						? FVec2{ -4.0f / static_cast<float>(Width), 0.0f } : ZeroVelocity;
				}
			}
			FPostProcessFrameDesc Desc{};
			Desc.CurrInvViewProj = StaticInvViewProj;
			Desc.PrevViewProj = StaticViewProj;
			Desc.JitterPixels = FVec2{ 0.0f, 0.0f };
			Desc.HistoryViewId = ViewId;
			MAHO_TEST_REQUIRE_MSG(Context, RunAndRequireTsr(Desc, "tsr-moving-block"),
				"TSR moving-block frame");
			if (Frame == 0u)
			{
				continue;
			}
			const FVec3 Interior = TemporalPixelAt(History, Width, BlockX0 + 2u, BlockY0 + 2u);
			const FVec3 TrailingEdge = TemporalPixelAt(History, Width, BlockX0, BlockY0 + 2u);
			const FVec3 LeftBackground = TemporalPixelAt(History, Width, BlockX0 - 1u, BlockY0 + 2u);
			const FVec3 Revealed = TemporalPixelAt(History, Width, BlockX0 - 3u, BlockY0 + 2u);
			const FVec3 FarBackground = TemporalPixelAt(History, Width, 2u, 2u);
			MAHO_TEST_CHECK_MSG(Context, Interior.X > 0.85f,
				std::format("the TSR moved block interior must stay foreground, got {}",
					Interior.X));
			MAHO_TEST_CHECK_MSG(Context, TrailingEdge.X > 0.8f,
				std::format("the TSR block 1px trailing edge must stay foreground, got {}",
					TrailingEdge.X));
			MAHO_TEST_CHECK_MSG(Context, LeftBackground.X < 0.5f,
				std::format("the TSR 3x3 depth dilation must not leave a bright ghost, got {}",
					LeftBackground.X));
			MAHO_TEST_CHECK_MSG(Context, Revealed.X < 0.15f,
				std::format("the TSR pixel the block just left must return to background, got {}",
					Revealed.X));
			MAHO_TEST_CHECK_MSG(Context, std::fabs(FarBackground.X - 0.1f) < 2.0e-2f,
				std::format("a TSR far flat background pixel must not drift, got {}",
					FarBackground.X));
		}
	}

	// (c) abrupt disocclusion
	{
		const U32 ViewId = 2u;
		for (U32 Frame = 0; Frame < 5u; ++Frame)
		{
			for (U32 Y = 0; Y < Height; ++Y)
			{
				for (U32 X = 0; X < Width; ++X)
				{
					const U32 Index = (Y * Width) + X;
					bool bForeground = false;
					if (Frame < 4u)
					{
						bForeground = X >= 10u && X < 22u && Y >= 10u && Y < 22u;
					}
					else
					{
						bForeground = X >= 1u && X < 7u && Y >= 1u && Y < 7u;
					}
					Colors[Index] = bForeground ? FVec3{ 0.95f, 0.95f, 0.95f }
						: FVec3{ 0.15f, 0.15f, 0.15f };
					Depths[Index] = bForeground ? 0.9f : 0.0f;
					Velocities[Index] = ZeroVelocity;
				}
			}
			FPostProcessFrameDesc Desc{};
			Desc.CurrInvViewProj = StaticInvViewProj;
			Desc.PrevViewProj = StaticViewProj;
			Desc.JitterPixels = FVec2{ 0.0f, 0.0f };
			Desc.HistoryViewId = ViewId;
			MAHO_TEST_REQUIRE_MSG(Context, RunAndRequireTsr(Desc, "tsr-disocclusion"),
				"TSR disocclusion frame");
			const FVec3 Centre = TemporalPixelAt(History, Width, 16u, 16u);
			const FVec3 FarBackground = TemporalPixelAt(History, Width, 30u, 30u);
			if (Frame < 4u)
			{
				MAHO_TEST_CHECK_MSG(Context, Centre.X > 0.9f,
					std::format("the TSR occluding foreground must be stable, got {}", Centre.X));
			}
			else
			{
				MAHO_TEST_CHECK_MSG(Context, Centre.X < 0.22f,
					std::format("the TSR revealed background must not retain the old ghost, got {}",
						Centre.X));
			}
			MAHO_TEST_CHECK_MSG(Context, std::fabs(FarBackground.X - 0.15f) < 2.0e-2f,
				std::format("a TSR untouched far background pixel must stay 0.15, got {}",
					FarBackground.X));
		}
	}

	// (d) zero velocity + 8-phase Halton
	{
		const U32 ViewId = 3u;
		FVec2 PrevJitter{ 0.0f, 0.0f };
		for (U32 Frame = 0; Frame < 8u; ++Frame)
		{
			const U32 Strip = ((Frame & 1u) == 0u) ? 16u : 17u;
			for (U32 Y = 0; Y < Height; ++Y)
			{
				for (U32 X = 0; X < Width; ++X)
				{
					const U32 Index = (Y * Width) + X;
					const bool bForeground = X == Strip;
					Colors[Index] = bForeground ? FVec3{ 1.0f, 1.0f, 1.0f }
						: FVec3{ 0.1f, 0.1f, 0.1f };
					Depths[Index] = bForeground ? 0.9f : 0.0f;
					Velocities[Index] = ZeroVelocity;
				}
			}
			FPostProcessFrameDesc Desc{};
			Desc.CurrInvViewProj = StaticInvViewProj;
			Desc.PrevViewProj = StaticViewProj;
			Desc.JitterPixels = PostProcessHaltonJitter(Frame, 8u, Width, Height);
			Desc.PrevJitterPixels = PrevJitter;
			Desc.HistoryViewId = ViewId;
			PrevJitter = Desc.JitterPixels;
			MAHO_TEST_REQUIRE_MSG(Context, RunAndRequireTsr(Desc, "tsr-halton-edge"),
				"TSR halton edge frame");
		}
		const FVec3 Edge = TemporalPixelAt(History, Width, 16u, 8u);
		const FVec3 Flat = TemporalPixelAt(History, Width, 4u, 8u);
		MAHO_TEST_CHECK_MSG(Context, Edge.X > 0.25f && Edge.X < 0.95f,
			std::format("the TSR 1px Halton edge must converge to an intermediate value, got {}",
				Edge.X));
		MAHO_TEST_CHECK_MSG(Context, std::fabs(Flat.X - 0.1f) < 2.0e-2f
			&& std::fabs(Flat.Y - 0.1f) < 2.0e-2f && std::fabs(Flat.Z - 0.1f) < 2.0e-2f,
			std::format("the TSR flat background must not drift over 8 phases, got {}", Flat.X));
	}

	Stats = Post.GetStats();
	MAHO_TEST_CHECK_MSG(Context, Stats.TaaPasses == 23u && Stats.TaaHistoryResets == 4u,
		std::format("TAA stats after the TSR half must stay 23 / 4, got {} / {}", Stats.TaaPasses,
			Stats.TaaHistoryResets));
	MAHO_TEST_CHECK_MSG(Context, Stats.TsrPasses == 23u && Stats.TsrHistoryResets == 4u,
		std::format("TSR stats must be 23 passes / 4 resets, got {} / {}", Stats.TsrPasses,
			Stats.TsrHistoryResets));
	MAHO_TEST_CHECK_MSG(Context, Stats.Frames == 46u,
		std::format("46 full post-process chains must have run, got {}", Stats.Frames));
	MAHO_TEST_CHECK_MSG(Context, Stats.TsrReconstructionPasses == 0u,
		"a 100% render scale TSR frame must not report a low-resolution reconstruction");

	Fixture.Stop(Context);
}

} // namespace

MAHO_TEST_CASE("GpuScene.MotionVectorCameraAndMovingObject", MotionVectorCameraAndMovingObject)
MAHO_TEST_CASE("PostProcess.TaaDynamicAntiGhostingAndDisocclusion", TaaDynamicAntiGhostingAndDisocclusion)
