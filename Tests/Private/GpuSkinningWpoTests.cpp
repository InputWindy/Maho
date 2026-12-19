/// @file
/// @brief Wave 2D real-device contracts for GPU skinning and foliage wind WPO.
///
/// Four focused cases drive the published `IVertexDeform` service on a real headless Vulkan device:
///  * `GpuScene.GpuSkinningLbsPrecision`       - 4-bone LBS against a double-precision oracle, the
///                                                Gram-Schmidt orthonormal basis, zero-weight fallback
///                                                and the previous-pose state machine.
///  * `GpuScene.FoliageWindWpoPhaseAndNormal`  - anchored pivot, wind displacement and continuity,
///                                                per-instance phase, MaxWpoExtent clamping, normal
///                                                perturbation and combined skinning + WPO.
///  * `GpuScene.DeformedMotionVectorAndTaaAntiGhosting` - deformed visibility, exact deformed screen
///                                                velocity and a real TAA resolve that rejects ghosting.
///  * `GpuScene.VsmDeformedDynamicZeroStaticRedraw` - deformed VSM casters redraw only the dynamic
///                                                slice: the static background is never dirtied or redrawn.
///
/// Every case asserts zero Vulkan validation messages and zero live GPU handles on teardown.
#include "TestFramework.h"
#include "DepthRasterDevice.h"
#include "DirectLightingDevice.h"
#include "RasterSheet.h"

#include <GpuScene/IDepthRaster.h>
#include <GpuScene/IDirectLighting.h>
#include <GpuScene/IGpuScene.h>
#include <GpuScene/IMotionVectorExport.h>
#include <GpuScene/IVertexDeform.h>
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
using namespace Maho::Test::RasterSheet;
namespace DepthDev = Maho::Test::DepthDevice;
namespace DirectDev = Maho::Test::DirectDevice;
using namespace Maho::Test::PlayerProcess;

// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
// Small scalar helpers
// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲

[[nodiscard]] bool Near(float A, float B, float Epsilon)
{
	return std::fabs(A - B) <= Epsilon;
}

[[nodiscard]] float Length3(const float X, const float Y, const float Z)
{
	return std::sqrt((X * X) + (Y * Y) + (Z * Z));
}

[[nodiscard]] float Distance3(const float AX, const float AY, const float AZ, const float BX,
	const float BY, const float BZ)
{
	return Length3(AX - BX, AY - BY, AZ - BZ);
}

[[nodiscard]] float Component3(const FVec3& Value, U32 Axis)
{
	return Axis == 0u ? Value.X : (Axis == 1u ? Value.Y : Value.Z);
}

[[nodiscard]] bool Finite3(const std::array<float, 3>& V)
{
	return std::isfinite(V[0]) && std::isfinite(V[1]) && std::isfinite(V[2]);
}

[[nodiscard]] bool Finite4(const std::array<float, 4>& V)
{
	return std::isfinite(V[0]) && std::isfinite(V[1]) && std::isfinite(V[2]) && std::isfinite(V[3]);
}

// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
// Bone palettes
// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲

[[nodiscard]] FBoneMatrix3x4 BoneRows(const std::array<float, 12>& Rows)
{
	FBoneMatrix3x4 Bone;
	Bone.Rows = Rows;
	return Bone;
}

[[nodiscard]] FBoneMatrix3x4 BoneIdentity()
{
	return BoneRows({ 1.0f, 0.0f, 0.0f, 0.0f,
		0.0f, 1.0f, 0.0f, 0.0f,
		0.0f, 0.0f, 1.0f, 0.0f });
}

[[nodiscard]] FBoneMatrix3x4 BoneTranslation(const float X, const float Y, const float Z)
{
	return BoneRows({ 1.0f, 0.0f, 0.0f, X,
		0.0f, 1.0f, 0.0f, Y,
		0.0f, 0.0f, 1.0f, Z });
}

/// 90 degrees about +Z followed by the translation (X, Y, Z).
[[nodiscard]] FBoneMatrix3x4 BoneRotate90ZTranslation(const float X, const float Y, const float Z)
{
	return BoneRows({ 0.0f, -1.0f, 0.0f, X,
		1.0f, 0.0f, 0.0f, Y,
		0.0f, 0.0f, 1.0f, Z });
}

[[nodiscard]] FBoneMatrix3x4 BoneScale(const float X, const float Y, const float Z)
{
	return BoneRows({ X, 0.0f, 0.0f, 0.0f,
		0.0f, Y, 0.0f, 0.0f,
		0.0f, 0.0f, Z, 0.0f });
}

// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
// Double-precision CPU oracle for 4-bone linear blend + Gram-Schmidt basis
// (mirrors KVertexDeformCommonGlsl.glsl: vdBlendBones / vdApplySkin / vdRotateSkin / vdBasis
//  with a zero wind offset, i.e. the pure skinning path).
// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲

struct FRefValue
{
	double Pos[3]{};
	double Normal[3]{};
	double Tangent[4]{};
	bool Fallback{};
};

[[nodiscard]] double RefLength3(const double X, const double Y, const double Z)
{
	return std::sqrt((X * X) + (Y * Y) + (Z * Z));
}

[[nodiscard]] FRefValue ReferenceSkin(const std::vector<FBoneMatrix3x4>& Bones, U32 FirstBone,
	U32 BoneCount, const FDeformSourceVertex& Vertex)
{
	FRefValue Out;
	double R[3][4] = { { 1.0, 0.0, 0.0, 0.0 }, { 0.0, 1.0, 0.0, 0.0 }, { 0.0, 0.0, 1.0, 0.0 } };
	double Sum = 0.0;
	for (const float Weight : Vertex.BoneWeights)
	{
		Sum += static_cast<double>(Weight);
	}
	bool Identity = false;
	if (!(Sum > 1.0e-8) || BoneCount == 0u)
	{
		Identity = true;
		Out.Fallback = true;
	}
	else
	{
		double Accum[3][4] = {};
		for (std::size_t K = 0; K < 4u; ++K)
		{
			const double Weight = static_cast<double>(Vertex.BoneWeights[K]) / Sum;
			if (!(Weight > 0.0))
			{
				continue;
			}
			U32 Index = Vertex.BoneIndices[K];
			if (Index >= BoneCount)
			{
				Index = 0u;
			}
			const std::size_t BoneIndex = static_cast<std::size_t>(FirstBone) + Index;
			if (BoneIndex >= Bones.size())
			{
				Out.Fallback = true;
				continue;
			}
			for (std::size_t Row = 0; Row < 3u; ++Row)
			{
				for (std::size_t Column = 0; Column < 4u; ++Column)
				{
					Accum[Row][Column] += Weight
						* static_cast<double>(Bones[BoneIndex].Rows[(Row * 4u) + Column]);
				}
			}
		}
		bool AllZero = true;
		for (const auto& Row : Accum)
		{
			for (const double Value : Row)
			{
				AllZero = AllZero && (Value == 0.0);
			}
		}
		if (AllZero)
		{
			Identity = true;
			Out.Fallback = true;
		}
		else
		{
			for (std::size_t Row = 0; Row < 3u; ++Row)
			{
				for (std::size_t Column = 0; Column < 4u; ++Column)
				{
					R[Row][Column] = Accum[Row][Column];
				}
			}
		}
	}
	(void)Identity;

	const double P[3] = { Vertex.Position.X, Vertex.Position.Y, Vertex.Position.Z };
	for (std::size_t Row = 0; Row < 3u; ++Row)
	{
		Out.Pos[Row] = (R[Row][0] * P[0]) + (R[Row][1] * P[1]) + (R[Row][2] * P[2]) + R[Row][3];
	}

	const double N[3] = { Vertex.Normal.X, Vertex.Normal.Y, Vertex.Normal.Z };
	double Normal[3];
	for (std::size_t Row = 0; Row < 3u; ++Row)
	{
		Normal[Row] = (R[Row][0] * N[0]) + (R[Row][1] * N[1]) + (R[Row][2] * N[2]);
	}
	double NormalLength = RefLength3(Normal[0], Normal[1], Normal[2]);
	if (NormalLength <= 1.0e-8)
	{
		Normal[0] = 0.0;
		Normal[1] = 1.0;
		Normal[2] = 0.0;
		NormalLength = 1.0;
	}
	for (double& Value : Normal)
	{
		Value /= NormalLength;
	}

	const double T[3] = { Vertex.Tangent.X, Vertex.Tangent.Y, Vertex.Tangent.Z };
	double Tangent[3];
	for (std::size_t Row = 0; Row < 3u; ++Row)
	{
		Tangent[Row] = (R[Row][0] * T[0]) + (R[Row][1] * T[1]) + (R[Row][2] * T[2]);
	}
	double TangentLength = RefLength3(Tangent[0], Tangent[1], Tangent[2]);
	if (TangentLength <= 1.0e-8)
	{
		Tangent[0] = 1.0;
		Tangent[1] = 0.0;
		Tangent[2] = 0.0;
		TangentLength = 1.0;
	}
	for (double& Value : Tangent)
	{
		Value /= TangentLength;
	}

	// Gram-Schmidt: the tangent is projected onto the new normal plane.
	const double Projection = (Tangent[0] * Normal[0]) + (Tangent[1] * Normal[1])
		+ (Tangent[2] * Normal[2]);
	for (std::size_t K = 0; K < 3u; ++K)
	{
		Tangent[K] -= Normal[K] * Projection;
	}
	TangentLength = RefLength3(Tangent[0], Tangent[1], Tangent[2]);
	if (TangentLength < 1.0e-6)
	{
		if (std::fabs(Normal[1]) < 0.9)
		{
			Tangent[0] = (Normal[1] * 0.0) - (Normal[2] * 1.0);
			Tangent[1] = (Normal[2] * 0.0) - (Normal[0] * 0.0);
			Tangent[2] = (Normal[0] * 1.0) - (Normal[1] * 0.0);
		}
		else
		{
			Tangent[0] = (Normal[1] * 0.0) - (Normal[2] * 0.0);
			Tangent[1] = (Normal[2] * 1.0) - (Normal[0] * 0.0);
			Tangent[2] = (Normal[0] * 0.0) - (Normal[1] * 1.0);
		}
		TangentLength = RefLength3(Tangent[0], Tangent[1], Tangent[2]);
	}
	if (TangentLength <= 1.0e-8)
	{
		Tangent[0] = 1.0;
		Tangent[1] = 0.0;
		Tangent[2] = 0.0;
		TangentLength = 1.0;
	}
	for (double& Value : Tangent)
	{
		Value /= TangentLength;
	}

	for (std::size_t K = 0; K < 3u; ++K)
	{
		Out.Normal[K] = Normal[K];
		Out.Tangent[K] = Tangent[K];
	}
	Out.Tangent[3] = static_cast<double>(Vertex.Tangent.W);
	return Out;
}

// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
// Shared real-device fixture: GPAG publication + geometry publication + deformation publication.
// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲

struct FDeformFixture : DepthDev::FFixture
{
	std::unique_ptr<IVertexDeform> Deform;
	FVertexDeformFrame DeformFrame;
	FVertexDeformResult DeformResult;

	static void AddPlan(FRDGPlan& Into, const FRDGPlan& Plan)
	{
		Into.Buffers += Plan.Buffers;
		Into.Textures += Plan.Textures;
		Into.Passes += Plan.Passes;
	}

	bool StartDeform(Test::FCaseContext& Context, U32 SlotCapacity, U32 MaxInstances, U32 MaxVertices)
	{
		if (!Start(Context))
		{
			return false;
		}
		Deform = GetService<IGpuScene>()->CreateVertexDeform();
		if (!Deform)
		{
			Error = "CreateVertexDeform returned null";
			return false;
		}
		return Deform->Initialize(SlotCapacity, MaxInstances, MaxVertices, MaxVertices, Error);
	}

	bool SubmitDeform(const FBatch& SceneBatch, const FVertexDeformBatch& DeformBatch)
	{
		Frame = {};
		Depth = {};
		Texture = {};
		Recorded = false;
		Feature.Setup = [this, &SceneBatch, &DeformBatch](IRDGBuilder& Graph, const FFrameAdvance& Advance)
		{
			const GeometryGpu::FPageChange Pin{ 0, 0, 0, Generation, Root };
			const bool Ok = Residency->Record(Graph, Advance.Slot,
					std::span(&Pin, Installed ? 0 : 1), {}, false, Frame.Geometry, Error)
				&& Scene->Record(Graph, Advance.Slot, SceneBatch, Frame.Scene, Error)
				&& Deform->Record(Graph, Frame.Scene, Frame.Geometry, DeformBatch, true, DeformFrame, Error);
			Recorded = Ok;
			if (!Ok)
			{
				Graph.FailFrame();
			}
		};
		FRDGPlan Plan{};
		AddPlan(Plan, GeometryGpu::ResidencyPlan(!Installed));
		AddPlan(Plan, ScenePlan(!Installed, true, false));
		AddPlan(Plan, VertexDeformPlan(true));
		const U64 Epoch = Execute(&Plan);
		Receipt = Render->GetLastFrameReceipt();
		return Epoch != 0u;
	}

	bool ReadDeform()
	{
		GeometryGpu::FGeometryResult Cut;
		if (!Drain())
		{
			Error = "deform frame drain failed";
			return false;
		}
		if (!Residency->Consume(Frame.Geometry, Cut, Error) || Cut.Fault)
		{
			return false;
		}
		if (!Deform->Ready(DeformFrame))
		{
			Error = "deform readback not ready";
			return false;
		}
		return Deform->Consume(DeformFrame, DeformResult, Error);
	}

	bool RunDeform(const FBatch& SceneBatch, const FVertexDeformBatch& DeformBatch)
	{
		return SubmitDeform(SceneBatch, DeformBatch) && ReadDeform();
	}

	void StopDeform(Test::FCaseContext& Context)
	{
		if (Deform)
		{
			MAHO_TEST_CHECK(Context, Deform->Close());
			Deform.reset();
		}
		Stop(Context);
	}
};

[[nodiscard]] const FVertexDeformVertexResult* DeformVertex(const FVertexDeformResult& Result, U32 Slot,
	U32 Index)
{
	for (const auto& Instance : Result.Instances)
	{
		if (Instance.SceneSlot == Slot && Index < Instance.VertexCount
			&& static_cast<std::size_t>(Instance.OutVertexOffset + Index) < Result.Vertices.size())
		{
			return &Result.Vertices[Instance.OutVertexOffset + Index];
		}
	}
	return nullptr;
}

// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
// 1) GpuScene.GpuSkinningLbsPrecision
// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲

void GpuSkinningLbsPrecision(Test::FCaseContext& Context)
{
	FDeformFixture F;
	MAHO_TEST_REQUIRE_MSG(Context, F.StartDeform(Context, 8u, 8u, 32u), F.Error);

	bool SceneBegun = false;
	const auto Run = [&](const FVertexDeformBatch& DeformBatch) -> bool
	{
		const FBatch SceneBatch = SceneBegun
			? FBatch{ Session, false, {} }
			: FBatch{ Session, true, { Plane(0, Opaque, 2) } };
		SceneBegun = true;
		if (!F.RunDeform(SceneBatch, DeformBatch))
		{
			return false;
		}
		return F.DeformResult.Fault == 0u;
	};

	

	// 鈹€鈹€ (a) identity: every output equals the rest pose. 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	{
		std::vector<FDeformSourceVertex> Sources(1);
		Sources[0].Position = { 0.3f, -0.7f, 1.1f };
		Sources[0].Normal = { 0.0f, 0.0f, 1.0f };
		Sources[0].Tangent = { 1.0f, 0.0f, 0.0f, 1.0f };
		std::vector<FBoneMatrix3x4> Bones{ BoneIdentity() };
		FVertexDeformInstance Instance;
		Instance.SceneSlot = 0;
		Instance.DeformType = EVertexDeformType::Skinning;
		Instance.VertexCount = 1;
		Instance.BoneCount = 1;
		Instance.PoseRevision = 1;
		Instance.bFirstFrame = true;
		FVertexDeformBatch Batch;
		Batch.Instances = { Instance };
		Batch.CurrBones = Bones;
		Batch.PrevBones = Bones;
		Batch.SourceVertices = Sources;
		MAHO_TEST_REQUIRE_MSG(Context, Run(Batch), F.Error);
		const auto* V = DeformVertex(F.DeformResult, 0, 0);
		MAHO_TEST_REQUIRE(Context, V != nullptr);
		MAHO_TEST_CHECK_MSG(Context, Near(V->CurrentPosition[0], Sources[0].Position.X, 1.0e-6f)
				&& Near(V->CurrentPosition[1], Sources[0].Position.Y, 1.0e-6f)
				&& Near(V->CurrentPosition[2], Sources[0].Position.Z, 1.0e-6f),
			"identity skinning must preserve the rest position");
		MAHO_TEST_CHECK_MSG(Context, Near(V->CurrentNormal[0], Sources[0].Normal.X, 1.0e-6f)
				&& Near(V->CurrentNormal[1], Sources[0].Normal.Y, 1.0e-6f)
				&& Near(V->CurrentNormal[2], Sources[0].Normal.Z, 1.0e-6f),
			"identity skinning must preserve the rest normal");
		MAHO_TEST_CHECK_MSG(Context, Near(V->CurrentTangent[0], Sources[0].Tangent.X, 1.0e-6f)
				&& Near(V->CurrentTangent[1], Sources[0].Tangent.Y, 1.0e-6f)
				&& Near(V->CurrentTangent[2], Sources[0].Tangent.Z, 1.0e-6f)
				&& Near(V->CurrentTangent[3], Sources[0].Tangent.W, 1.0e-6f),
			"identity skinning must preserve the rest tangent and handedness");
		MAHO_TEST_CHECK_MSG(Context, V->PreviousPosition[0] == V->CurrentPosition[0]
				&& V->PreviousPosition[1] == V->CurrentPosition[1]
				&& V->PreviousPosition[2] == V->CurrentPosition[2],
			"the first frame must set the previous position equal to the current one");
	}

	// 鈹€鈹€ (b) single-axis translation + 90 degree Z rotation against the double oracle. 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	{
		std::vector<FDeformSourceVertex> Sources(2);
		Sources[0].Position = { 1.0f, 2.0f, 0.5f };
		Sources[0].Normal = { 0.0f, 0.0f, 1.0f };
		Sources[0].Tangent = { 1.0f, 0.0f, 0.0f, 1.0f };
		Sources[1].Position = { -0.5f, 0.25f, -1.0f };
		Sources[1].Normal = { 0.0f, 1.0f, 0.0f };
		Sources[1].Tangent = { 0.0f, 0.0f, 1.0f, -1.0f };
		for (auto& Source : Sources)
		{
			Source.BoneIndices = { 0u, 0u, 0u, 0u };
			Source.BoneWeights = { 1.0f, 0.0f, 0.0f, 0.0f };
		}
		std::vector<FBoneMatrix3x4> Bones{ BoneRotate90ZTranslation(2.0f, 3.0f, 0.0f) };
		FVertexDeformInstance Instance;
		Instance.SceneSlot = 0;
		Instance.DeformType = EVertexDeformType::Skinning;
		Instance.VertexCount = 2;
		Instance.BoneCount = 1;
		Instance.PoseRevision = 2;
		Instance.bFirstFrame = true;
		FVertexDeformBatch Batch;
		Batch.Instances = { Instance };
		Batch.CurrBones = Bones;
		Batch.SourceVertices = Sources;
		MAHO_TEST_REQUIRE_MSG(Context, Run(Batch), F.Error);
		for (U32 Index = 0; Index < 2u; ++Index)
		{
			const auto* V = DeformVertex(F.DeformResult, 0, Index);
			MAHO_TEST_REQUIRE(Context, V != nullptr);
			const FRefValue Ref = ReferenceSkin(Bones, 0u, 1u, Sources[Index]);
			MAHO_TEST_CHECK_MSG(Context, Near(V->CurrentPosition[0], static_cast<float>(Ref.Pos[0]), 1.0e-4f)
					&& Near(V->CurrentPosition[1], static_cast<float>(Ref.Pos[1]), 1.0e-4f)
					&& Near(V->CurrentPosition[2], static_cast<float>(Ref.Pos[2]), 1.0e-4f),
				std::format("rotation+translation position mismatch at vertex {}: ({}, {}, {}) vs ({}, {}, {})",
					Index, V->CurrentPosition[0], V->CurrentPosition[1], V->CurrentPosition[2],
					Ref.Pos[0], Ref.Pos[1], Ref.Pos[2]));
			MAHO_TEST_CHECK_MSG(Context, Near(V->CurrentNormal[0], static_cast<float>(Ref.Normal[0]), 1.0e-4f)
					&& Near(V->CurrentNormal[1], static_cast<float>(Ref.Normal[1]), 1.0e-4f)
					&& Near(V->CurrentNormal[2], static_cast<float>(Ref.Normal[2]), 1.0e-4f),
				"rotation+translation normal mismatch");
			MAHO_TEST_CHECK_MSG(Context, Near(V->CurrentTangent[0], static_cast<float>(Ref.Tangent[0]), 1.0e-4f)
					&& Near(V->CurrentTangent[1], static_cast<float>(Ref.Tangent[1]), 1.0e-4f)
					&& Near(V->CurrentTangent[2], static_cast<float>(Ref.Tangent[2]), 1.0e-4f)
					&& Near(V->CurrentTangent[3], static_cast<float>(Ref.Tangent[3]), 1.0e-4f),
				"rotation+translation tangent mismatch");
		}
	}

	// 鈹€鈹€ (c) 4-bone multi-weight blend including unnormalized weight sums 0.5 and 2.0. 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	{
		std::vector<FDeformSourceVertex> Sources(4);
		for (U32 Index = 0; Index < 4u; ++Index)
		{
			Sources[Index].Position = { 0.5f * static_cast<float>(Index), 1.0f - static_cast<float>(Index),
				0.25f * static_cast<float>(Index) };
			Sources[Index].Normal = { 0.6f, 0.8f, 0.0f };
			Sources[Index].Tangent = { -0.8f, 0.6f, 0.0f, 1.0f };
			Sources[Index].BoneIndices = { 0u, 1u, 2u, 3u };
		}
		Sources[0].BoneWeights = { 0.4f, 0.3f, 0.2f, 0.1f }; // sum 1.0
		Sources[1].BoneWeights = { 0.25f, 0.25f, 0.0f, 0.0f }; // sum 0.5, must normalize
		Sources[2].BoneWeights = { 1.0f, 1.0f, 1.0f, 1.0f }; // sum 4.0
		Sources[3].BoneWeights = { 0.5f, 0.5f, 1.0f, 0.0f }; // sum 2.0
		std::vector<FBoneMatrix3x4> Bones{ BoneTranslation(1.0f, 0.0f, 0.0f),
			BoneTranslation(0.0f, 2.0f, 0.0f), BoneTranslation(0.0f, 0.0f, 3.0f),
			BoneRotate90ZTranslation(0.0f, 0.0f, 0.0f) };
		FVertexDeformInstance Instance;
		Instance.SceneSlot = 0;
		Instance.DeformType = EVertexDeformType::Skinning;
		Instance.VertexCount = 4;
		Instance.BoneCount = 4;
		Instance.PoseRevision = 3;
		Instance.bFirstFrame = true;
		FVertexDeformBatch Batch;
		Batch.Instances = { Instance };
		Batch.CurrBones = Bones;
		Batch.SourceVertices = Sources;
		MAHO_TEST_REQUIRE_MSG(Context, Run(Batch), F.Error);
		for (U32 Index = 0; Index < 4u; ++Index)
		{
			const auto* V = DeformVertex(F.DeformResult, 0, Index);
			MAHO_TEST_REQUIRE(Context, V != nullptr);
			const FRefValue Ref = ReferenceSkin(Bones, 0u, 4u, Sources[Index]);
			MAHO_TEST_CHECK_MSG(Context, Near(V->CurrentPosition[0], static_cast<float>(Ref.Pos[0]), 1.0e-4f)
					&& Near(V->CurrentPosition[1], static_cast<float>(Ref.Pos[1]), 1.0e-4f)
					&& Near(V->CurrentPosition[2], static_cast<float>(Ref.Pos[2]), 1.0e-4f),
				std::format("4-bone blend position mismatch at vertex {}", Index));
			MAHO_TEST_CHECK_MSG(Context, Near(V->CurrentNormal[0], static_cast<float>(Ref.Normal[0]), 1.0e-4f)
					&& Near(V->CurrentNormal[1], static_cast<float>(Ref.Normal[1]), 1.0e-4f)
					&& Near(V->CurrentNormal[2], static_cast<float>(Ref.Normal[2]), 1.0e-4f),
				std::format("4-bone blend normal mismatch at vertex {}", Index));
			MAHO_TEST_CHECK_MSG(Context, Near(V->CurrentTangent[0], static_cast<float>(Ref.Tangent[0]), 1.0e-4f)
					&& Near(V->CurrentTangent[1], static_cast<float>(Ref.Tangent[1]), 1.0e-4f)
					&& Near(V->CurrentTangent[2], static_cast<float>(Ref.Tangent[2]), 1.0e-4f),
				std::format("4-bone blend tangent mismatch at vertex {}", Index));
		}
	}

	// 鈹€鈹€ (d) non-uniform scale: position exact, basis stays strictly orthonormal. 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	{
		std::vector<FDeformSourceVertex> Sources(1);
		Sources[0].Position = { 0.5f, 1.5f, -0.25f };
		Sources[0].Normal = { 0.70710678f, 0.70710678f, 0.0f };
		Sources[0].Tangent = { 0.70710678f, -0.70710678f, 0.0f, 1.0f };
		std::vector<FBoneMatrix3x4> Bones{ BoneScale(2.0f, 0.5f, 1.0f) };
		FVertexDeformInstance Instance;
		Instance.SceneSlot = 0;
		Instance.DeformType = EVertexDeformType::Skinning;
		Instance.VertexCount = 1;
		Instance.BoneCount = 1;
		Instance.PoseRevision = 4;
		Instance.bFirstFrame = true;
		FVertexDeformBatch Batch;
		Batch.Instances = { Instance };
		Batch.CurrBones = Bones;
		Batch.SourceVertices = Sources;
		MAHO_TEST_REQUIRE_MSG(Context, Run(Batch), F.Error);
		const auto* V = DeformVertex(F.DeformResult, 0, 0);
		MAHO_TEST_REQUIRE(Context, V != nullptr);
		MAHO_TEST_CHECK_MSG(Context, Near(V->CurrentPosition[0], 1.0f, 1.0e-5f)
				&& Near(V->CurrentPosition[1], 0.75f, 1.0e-5f)
				&& Near(V->CurrentPosition[2], -0.25f, 1.0e-5f),
			"non-uniform scale must map the position exactly");
		const float NormalLength = Length3(V->CurrentNormal[0], V->CurrentNormal[1], V->CurrentNormal[2]);
		const float TangentLength = Length3(V->CurrentTangent[0], V->CurrentTangent[1],
			V->CurrentTangent[2]);
		const float OrthoDot = (V->CurrentNormal[0] * V->CurrentTangent[0])
			+ (V->CurrentNormal[1] * V->CurrentTangent[1])
			+ (V->CurrentNormal[2] * V->CurrentTangent[2]);
		MAHO_TEST_CHECK_MSG(Context, std::fabs(NormalLength - 1.0f) < 1.0e-4f,
			std::format("non-uniform scale normal length {} is not unit", NormalLength));
		MAHO_TEST_CHECK_MSG(Context, std::fabs(TangentLength - 1.0f) < 1.0e-4f,
			std::format("non-uniform scale tangent length {} is not unit", TangentLength));
		MAHO_TEST_CHECK_MSG(Context, std::fabs(OrthoDot) < 1.0e-4f,
			std::format("Gram-Schmidt must make normal and tangent orthogonal, dot = {}", OrthoDot));
		const FRefValue Ref = ReferenceSkin(Bones, 0u, 1u, Sources[0]);
		MAHO_TEST_CHECK_MSG(Context, Near(V->CurrentNormal[0], static_cast<float>(Ref.Normal[0]), 1.0e-4f)
				&& Near(V->CurrentNormal[1], static_cast<float>(Ref.Normal[1]), 1.0e-4f)
				&& Near(V->CurrentNormal[2], static_cast<float>(Ref.Normal[2]), 1.0e-4f),
			"non-uniform scale normal must match the double-precision Gram-Schmidt reference");
		MAHO_TEST_CHECK_MSG(Context, Near(V->CurrentTangent[0], static_cast<float>(Ref.Tangent[0]), 1.0e-4f)
				&& Near(V->CurrentTangent[1], static_cast<float>(Ref.Tangent[1]), 1.0e-4f)
				&& Near(V->CurrentTangent[2], static_cast<float>(Ref.Tangent[2]), 1.0e-4f),
			"non-uniform scale tangent must match the double-precision Gram-Schmidt reference");
	}

	// 鈹€鈹€ (e) zero weights: identity fallback, no NaN, and the FallbackZeroWeight counter fires. 鈹€鈹€
	{
		std::vector<FDeformSourceVertex> Sources(1);
		Sources[0].Position = { 2.0f, 1.0f, -3.0f };
		Sources[0].Normal = { 0.0f, 1.0f, 0.0f };
		Sources[0].Tangent = { 1.0f, 0.0f, 0.0f, 1.0f };
		Sources[0].BoneIndices = { 0u, 1u, 2u, 3u };
		Sources[0].BoneWeights = { 0.0f, 0.0f, 0.0f, 0.0f };
		std::vector<FBoneMatrix3x4> Bones{ BoneTranslation(5.0f, 0.0f, 0.0f),
			BoneTranslation(0.0f, 5.0f, 0.0f), BoneTranslation(0.0f, 0.0f, 5.0f),
			BoneTranslation(-5.0f, -5.0f, -5.0f) };
		FVertexDeformInstance Instance;
		Instance.SceneSlot = 0;
		Instance.DeformType = EVertexDeformType::Skinning;
		Instance.VertexCount = 1;
		Instance.BoneCount = 4;
		Instance.PoseRevision = 5;
		Instance.bFirstFrame = true;
		FVertexDeformBatch Batch;
		Batch.Instances = { Instance };
		Batch.CurrBones = Bones;
		Batch.SourceVertices = Sources;
		MAHO_TEST_REQUIRE_MSG(Context, Run(Batch), F.Error);
		const auto* V = DeformVertex(F.DeformResult, 0, 0);
		MAHO_TEST_REQUIRE(Context, V != nullptr);
		MAHO_TEST_CHECK_MSG(Context, Finite3(V->CurrentPosition) && Finite3(V->CurrentNormal)
				&& Finite4(V->CurrentTangent),
			"a zero-weight vertex must not produce NaN or infinity");
		MAHO_TEST_CHECK_MSG(Context, Near(V->CurrentPosition[0], Sources[0].Position.X, 1.0e-6f)
				&& Near(V->CurrentPosition[1], Sources[0].Position.Y, 1.0e-6f)
				&& Near(V->CurrentPosition[2], Sources[0].Position.Z, 1.0e-6f),
			"a zero-weight vertex must fall back to the identity transform instead of collapsing");
		MAHO_TEST_CHECK_MSG(Context, F.DeformResult.Header[11] > 0u,
			std::format("FallbackZeroWeight counter must increment, Header[11] = {}",
				F.DeformResult.Header[11]));
		MAHO_TEST_CHECK_MSG(Context, F.DeformResult.Fault == 0u,
			"a weight fallback is not a fault");
	}

	// 鈹€鈹€ (f) previous-pose state machine: first frame, sequential revision, pause, revision jump. 鈹€
	{
		std::vector<FDeformSourceVertex> Sources(1);
		Sources[0].Position = { 1.0f, 2.0f, 0.5f };
		Sources[0].Normal = { 0.0f, 0.0f, 1.0f };
		Sources[0].Tangent = { 1.0f, 0.0f, 0.0f, 1.0f };
		Sources[0].BoneWeights = { 1.0f, 0.0f, 0.0f, 0.0f };
		const auto MakeInstance = [](U64 PoseRevision, bool bFirstFrame, bool bPaused)
		{
			FVertexDeformInstance Instance;
			Instance.SceneSlot = 0;
			Instance.DeformType = EVertexDeformType::Skinning;
			Instance.VertexCount = 1;
			Instance.BoneCount = 1;
			Instance.PoseRevision = PoseRevision;
			Instance.bFirstFrame = bFirstFrame;
			Instance.bPaused = bPaused;
			return Instance;
		};
		const auto MakeBatch = [&](U64 PoseRevision, bool bFirstFrame, bool bPaused,
			const FBoneMatrix3x4& Current, const FBoneMatrix3x4& Previous)
		{
			FVertexDeformBatch Batch;
			Batch.Instances = { MakeInstance(PoseRevision, bFirstFrame, bPaused) };
			Batch.CurrBones = { Current };
			Batch.PrevBones = { Previous };
			Batch.SourceVertices = Sources;
			return Batch;
		};
		const auto CheckPrevMatches = [&](const FBoneMatrix3x4& Matrix, const char* Label)
		{
			const auto* V = DeformVertex(F.DeformResult, 0, 0);
			MAHO_TEST_REQUIRE(Context, V != nullptr);
			std::vector<FBoneMatrix3x4> One{ Matrix };
			const FRefValue Ref = ReferenceSkin(One, 0u, 1u, Sources[0]);
			MAHO_TEST_CHECK_MSG(Context, Near(V->PreviousPosition[0], static_cast<float>(Ref.Pos[0]), 1.0e-4f)
					&& Near(V->PreviousPosition[1], static_cast<float>(Ref.Pos[1]), 1.0e-4f)
					&& Near(V->PreviousPosition[2], static_cast<float>(Ref.Pos[2]), 1.0e-4f),
				std::format("previous position must match the previous bone matrix ({})", Label));
		};
		// first frame: previous equals current even with a different previous palette.
		MAHO_TEST_REQUIRE_MSG(Context, Run(MakeBatch(100u, true, false, BoneTranslation(1.0f, 0.0f, 0.0f),
			BoneTranslation(0.0f, 2.0f, 0.0f))), F.Error);
		{
			const auto* V = DeformVertex(F.DeformResult, 0, 0);
			MAHO_TEST_REQUIRE(Context, V != nullptr);
			MAHO_TEST_CHECK_MSG(Context, V->PreviousPosition[0] == V->CurrentPosition[0]
					&& V->PreviousPosition[1] == V->CurrentPosition[1]
					&& V->PreviousPosition[2] == V->CurrentPosition[2],
				"bFirstFrame must publish zero motion (previous equals current)");
			CheckPrevMatches(BoneTranslation(1.0f, 0.0f, 0.0f), "first frame equals current");
		}
		// sequential revision N -> N+1: previous comes from the previous palette and differs.
		MAHO_TEST_REQUIRE_MSG(Context, Run(MakeBatch(101u, false, false, BoneTranslation(3.0f, 0.0f, 0.0f),
			BoneTranslation(1.0f, 0.0f, 0.0f))), F.Error);
		{
			const auto* V = DeformVertex(F.DeformResult, 0, 0);
			MAHO_TEST_REQUIRE(Context, V != nullptr);
			const float Delta = Distance3(V->PreviousPosition[0], V->PreviousPosition[1],
				V->PreviousPosition[2], V->CurrentPosition[0], V->CurrentPosition[1],
				V->CurrentPosition[2]);
			MAHO_TEST_CHECK_MSG(Context, Delta > 1.0f,
				std::format("a sequential pose revision must publish non-zero motion, got {}", Delta));
			CheckPrevMatches(BoneTranslation(1.0f, 0.0f, 0.0f), "sequential N -> N+1");
		}
		// pause: previous is forced back onto current.
		MAHO_TEST_REQUIRE_MSG(Context, Run(MakeBatch(102u, false, true, BoneTranslation(4.0f, 0.0f, 0.0f),
			BoneTranslation(0.0f, 0.0f, 0.0f))), F.Error);
		{
			const auto* V = DeformVertex(F.DeformResult, 0, 0);
			MAHO_TEST_REQUIRE(Context, V != nullptr);
			MAHO_TEST_CHECK_MSG(Context, V->PreviousPosition[0] == V->CurrentPosition[0]
					&& V->PreviousPosition[1] == V->CurrentPosition[1]
					&& V->PreviousPosition[2] == V->CurrentPosition[2],
				"bPaused must publish zero motion (previous equals current)");
		}
		// revision jump > 1: the history is reset, previous equals current.
		MAHO_TEST_REQUIRE_MSG(Context, Run(MakeBatch(105u, false, false, BoneTranslation(5.0f, 0.0f, 0.0f),
			BoneTranslation(0.0f, 0.0f, 0.0f))), F.Error);
		{
			const auto* V = DeformVertex(F.DeformResult, 0, 0);
			MAHO_TEST_REQUIRE(Context, V != nullptr);
			MAHO_TEST_CHECK_MSG(Context, V->PreviousPosition[0] == V->CurrentPosition[0]
					&& V->PreviousPosition[1] == V->CurrentPosition[1]
					&& V->PreviousPosition[2] == V->CurrentPosition[2],
				"a pose revision jump greater than one must reset the history");
		}
	}

	F.StopDeform(Context);
}

// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
// 2) GpuScene.FoliageWindWpoPhaseAndNormal
// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲

[[nodiscard]] FFoliageWindParams WindAt(const float Time, const float Strength, const float Extent,
	const float Perturb)
{
	FFoliageWindParams Wind;
	Wind.Direction = { 1.0f, 0.0f, 0.0f };
	Wind.Strength = Strength;
	Wind.Time = Time;
	Wind.GustStrength = 0.0f;
	Wind.Frequency = 1.5f;
	Wind.Turbulence = 0.0f;
	Wind.HeightScale = 1.0f;
	Wind.BendExponent = 1.5f;
	Wind.MaxWpoExtent = Extent;
	Wind.NormalPerturbScale = Perturb;
	return Wind;
}

void FoliageWindWpoPhaseAndNormal(Test::FCaseContext& Context)
{
	FDeformFixture F;
	MAHO_TEST_REQUIRE_MSG(Context, F.StartDeform(Context, 8u, 8u, 32u), F.Error);

	bool SceneBegun = false;
	const auto Run = [&](const FVertexDeformBatch& DeformBatch) -> bool
	{
		const FBatch SceneBatch = SceneBegun
			? FBatch{ Session, false, {} }
			: FBatch{ Session, true, { Plane(0, Opaque, 2) } };
		SceneBegun = true;
		if (!F.RunDeform(SceneBatch, DeformBatch))
		{
			return false;
		}
		return F.DeformResult.Fault == 0u;
	};
	

	// Base pivot (weight 0) and tip (weight 1, one unit above the anchor).
	std::vector<FDeformSourceVertex> Sources(2);
	Sources[0].Position = { 0.0f, 0.0f, 0.0f };
	Sources[0].Normal = { 0.0f, 1.0f, 0.0f };
	Sources[0].Tangent = { 1.0f, 0.0f, 0.0f, 1.0f };
	Sources[0].WindWeight = 0.0f;
	Sources[0].WindPhase = 0.0f;
	Sources[0].WindAnchor = { 0.0f, 0.0f, 0.0f };
	Sources[0].BoneWeights = { 1.0f, 0.0f, 0.0f, 0.0f };
	Sources[1].Position = { 0.0f, 1.0f, 0.0f };
	Sources[1].Normal = { 0.0f, 1.0f, 0.0f };
	Sources[1].Tangent = { 1.0f, 0.0f, 0.0f, 1.0f };
	Sources[1].WindWeight = 1.0f;
	Sources[1].WindPhase = 0.0f;
	Sources[1].WindAnchor = { 0.0f, 0.0f, 0.0f };
	Sources[1].BoneWeights = { 1.0f, 0.0f, 0.0f, 0.0f };

	const auto MakeInstance = [](U32 Slot, EVertexDeformType Type, const FFoliageWindParams& Current,
		const FFoliageWindParams& Previous, bool bFirstFrame, U64 PoseRevision, U32 VertexCount)
	{
		FVertexDeformInstance Instance;
		Instance.SceneSlot = Slot;
		Instance.DeformType = Type;
		Instance.VertexOffset = 0u;
		Instance.VertexCount = VertexCount;
		Instance.BoneCount = 1u;
		Instance.CurrBoneOffset = 0u;
		Instance.PrevBoneOffset = 0u;
		Instance.PoseRevision = PoseRevision;
		Instance.bFirstFrame = bFirstFrame;
		Instance.CurrWind = Current;
		Instance.PrevWind = Previous;
		return Instance;
	};
	const std::vector<FBoneMatrix3x4> IdentityBone{ BoneIdentity() };

	const auto CheckBasis = [&](const FVertexDeformVertexResult& V, const char* Label)
	{
		const float NormalLength = Length3(V.CurrentNormal[0], V.CurrentNormal[1], V.CurrentNormal[2]);
		const float TangentLength = Length3(V.CurrentTangent[0], V.CurrentTangent[1],
			V.CurrentTangent[2]);
		const float Dot = (V.CurrentNormal[0] * V.CurrentTangent[0])
			+ (V.CurrentNormal[1] * V.CurrentTangent[1])
			+ (V.CurrentNormal[2] * V.CurrentTangent[2]);
		MAHO_TEST_CHECK_MSG(Context, std::fabs(NormalLength - 1.0f) < 1.0e-4f,
			std::format("{}: normal length {} is not unit", Label, NormalLength));
		MAHO_TEST_CHECK_MSG(Context, std::fabs(TangentLength - 1.0f) < 1.0e-4f,
			std::format("{}: tangent length {} is not unit", Label, TangentLength));
		MAHO_TEST_CHECK_MSG(Context, std::fabs(Dot) < 1.0e-4f,
			std::format("{}: normal and tangent are not orthogonal, dot = {}", Label, Dot));
		MAHO_TEST_CHECK_MSG(Context, Finite3(V.CurrentPosition) && Finite3(V.CurrentNormal)
				&& Finite4(V.CurrentTangent),
			std::format("{}: wind output contains NaN or infinity", Label));
		MAHO_TEST_CHECK_MSG(Context, std::fabs(V.CurrentTangent[3] - 1.0f) < 1.0e-6f,
			std::format("{}: tangent handedness must be preserved", Label));
	};

	// 鈹€鈹€ (a)(b) anchored pivot, directional tip displacement, continuity, previous time. 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	float TipAt[3] = { 0.0f, 0.0f, 0.0f };
	for (U32 Frame = 0; Frame < 3u; ++Frame)
	{
		const float Time = 0.3f + (0.001f * static_cast<float>(Frame));
		const float PreviousTime = 0.3f + (0.001f * static_cast<float>(Frame == 0u ? 0u : Frame - 1u));
		FVertexDeformBatch Batch;
		Batch.Instances = { MakeInstance(0u, EVertexDeformType::FoliageWindWpo,
			WindAt(Time, 1.0f, 0.0f, 0.25f), WindAt(PreviousTime, 1.0f, 0.0f, 0.25f),
			Frame == 0u, Frame + 1u, 2u) };
		Batch.CurrBones = IdentityBone;
		Batch.SourceVertices = Sources;
		MAHO_TEST_REQUIRE_MSG(Context, Run(Batch), F.Error);
		const auto* Base = DeformVertex(F.DeformResult, 0, 0);
		const auto* Tip = DeformVertex(F.DeformResult, 0, 1);
		MAHO_TEST_REQUIRE(Context, Base != nullptr && Tip != nullptr);
		MAHO_TEST_CHECK_MSG(Context, Base->CurrentPosition[0] == Sources[0].Position.X
				&& Base->CurrentPosition[1] == Sources[0].Position.Y
				&& Base->CurrentPosition[2] == Sources[0].Position.Z,
			"the zero-weight base pivot must stay strictly fixed");
		const float DX = Tip->CurrentPosition[0] - Sources[1].Position.X;
		const float DY = Tip->CurrentPosition[1] - Sources[1].Position.Y;
		const float DZ = Tip->CurrentPosition[2] - Sources[1].Position.Z;
		MAHO_TEST_CHECK_MSG(Context, DX > 0.5f,
			std::format("tip must displace along the wind direction, +X displacement {}", DX));
		MAHO_TEST_CHECK_MSG(Context, std::fabs(DY) < 1.0e-5f && std::fabs(DZ) < 1.0e-5f,
			std::format("tip displacement must be along the wind axis, got ({}, {}, {})", DX, DY, DZ));
		CheckBasis(*Tip, "wind tip");
		CheckBasis(*Base, "wind pivot");
		if (Frame == 0u)
		{
			MAHO_TEST_CHECK_MSG(Context, Tip->PreviousPosition[0] == Tip->CurrentPosition[0]
					&& Tip->PreviousPosition[1] == Tip->CurrentPosition[1]
					&& Tip->PreviousPosition[2] == Tip->CurrentPosition[2],
				"the first frame must publish zero wind motion");
		}
		else
		{
			const float Motion = Distance3(Tip->PreviousPosition[0], Tip->PreviousPosition[1],
				Tip->PreviousPosition[2], Tip->CurrentPosition[0], Tip->CurrentPosition[1],
				Tip->CurrentPosition[2]);
			MAHO_TEST_CHECK_MSG(Context, Motion > 1.0e-5f,
				std::format("CurrTime vs PrevTime must publish wind motion, got {}", Motion));
			MAHO_TEST_CHECK_MSG(Context, Motion < 0.05f,
				std::format("wind displacement must be continuous across 1 ms, got delta {}", Motion));
			MAHO_TEST_CHECK_MSG(Context, DX > TipAt[0],
				std::format("wind displacement must advance continuously, {} -> {}", TipAt[0], DX));
		}
		TipAt[0] = DX;
		TipAt[1] = DY;
		TipAt[2] = DZ;
	}

	// 鈹€鈹€ (c) two instances with distinct InstanceOrigin must not move in lockstep. 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	{
		FVertexDeformBatch Batch;
		FVertexDeformInstance A = MakeInstance(0u, EVertexDeformType::FoliageWindWpo,
			WindAt(0.3f, 1.0f, 0.0f, 0.25f), WindAt(0.3f, 1.0f, 0.0f, 0.25f), true, 10u, 2u);
		FVertexDeformInstance B = A;
		B.SceneSlot = 1u;
		B.InstanceOrigin = { 256.0f, 0.0f, 0.0f };
		A.InstanceOrigin = { 0.0f, 0.0f, 0.0f };
		Batch.Instances = { A, B };
		Batch.CurrBones = IdentityBone;
		Batch.SourceVertices = Sources;
		MAHO_TEST_REQUIRE_MSG(Context, Run(Batch), F.Error);
		const auto* TipA = DeformVertex(F.DeformResult, 0u, 1u);
		const auto* TipB = DeformVertex(F.DeformResult, 1u, 1u);
		MAHO_TEST_REQUIRE(Context, TipA != nullptr && TipB != nullptr);
		const float OffsetA = TipA->CurrentPosition[0] - Sources[1].Position.X;
		const float OffsetB = TipB->CurrentPosition[0] - Sources[1].Position.X;
		MAHO_TEST_CHECK_MSG(Context, std::fabs(OffsetA - OffsetB) > 0.1f,
			std::format("distinct origins must not be in lockstep: A = {}, B = {}", OffsetA, OffsetB));
	}

	// 鈹€鈹€ (d) MaxWpoExtent strictly clamps and the ClampedWpo counter fires. 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	{
		const float Extent = 0.05f;
		FVertexDeformBatch Batch;
		Batch.Instances = { MakeInstance(0u, EVertexDeformType::FoliageWindWpo,
			WindAt(0.3f, 1.0f, Extent, 0.25f), WindAt(0.3f, 1.0f, Extent, 0.25f), true, 20u, 2u) };
		Batch.CurrBones = IdentityBone;
		Batch.SourceVertices = Sources;
		MAHO_TEST_REQUIRE_MSG(Context, Run(Batch), F.Error);
		const auto* Tip = DeformVertex(F.DeformResult, 0u, 1u);
		MAHO_TEST_REQUIRE(Context, Tip != nullptr);
		const float ExtentNow = Distance3(Tip->CurrentPosition[0], Tip->CurrentPosition[1],
			Tip->CurrentPosition[2], Sources[1].Position.X, Sources[1].Position.Y,
			Sources[1].Position.Z);
		MAHO_TEST_CHECK_MSG(Context, ExtentNow <= Extent + 1.0e-4f,
			std::format("MaxWpoExtent {} was exceeded: got {}", Extent, ExtentNow));
		MAHO_TEST_CHECK_MSG(Context, ExtentNow > Extent - 1.0e-3f,
			std::format("the clamp must be active at this strength, got {}", ExtentNow));
		MAHO_TEST_CHECK_MSG(Context, F.DeformResult.Header[12] > 0u,
			std::format("ClampedWpo counter must increment, Header[12] = {}",
				F.DeformResult.Header[12]));
	}

	// 鈹€鈹€ (e) perturbed normal stays unit, tilts with the wind, tangent stays orthogonal. 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	{
		FVertexDeformBatch Batch;
		Batch.Instances = { MakeInstance(0u, EVertexDeformType::FoliageWindWpo,
			WindAt(0.3f, 1.0f, 0.0f, 1.0f), WindAt(0.3f, 1.0f, 0.0f, 1.0f), true, 30u, 2u) };
		Batch.CurrBones = IdentityBone;
		Batch.SourceVertices = Sources;
		MAHO_TEST_REQUIRE_MSG(Context, Run(Batch), F.Error);
		const auto* Tip = DeformVertex(F.DeformResult, 0u, 1u);
		MAHO_TEST_REQUIRE(Context, Tip != nullptr);
		CheckBasis(*Tip, "perturbed wind tip");
		const float DisplacementX = Tip->CurrentPosition[0] - Sources[1].Position.X;
		MAHO_TEST_CHECK_MSG(Context, DisplacementX > 0.5f,
			"the perturbation case must have a strong wind displacement");
		MAHO_TEST_CHECK_MSG(Context, Tip->CurrentNormal[0] * DisplacementX > 1.0e-3f,
			std::format("the normal must tilt toward the wind displacement, n.x = {}, d.x = {}",
				Tip->CurrentNormal[0], DisplacementX));
		MAHO_TEST_CHECK_MSG(Context, std::fabs(Tip->CurrentNormal[1]) < 0.9999f,
			"the perturbed normal must differ from the rest normal");
	}

	// 鈹€鈹€ (f) SkinningAndWpo applies the skin transform and the wind displacement. 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	{
		const FFoliageWindParams Wind = WindAt(0.3f, 1.0f, 0.0f, 0.25f);
		const std::vector<FBoneMatrix3x4> SkinBone{ BoneTranslation(1.0f, 0.0f, 0.0f) };
		FVertexDeformBatch Batch;
		FVertexDeformInstance Skin = MakeInstance(0u, EVertexDeformType::Skinning, Wind, Wind, true,
			40u, 2u);
		FVertexDeformInstance WindOnly = MakeInstance(1u, EVertexDeformType::FoliageWindWpo, Wind, Wind,
			true, 40u, 2u);
		WindOnly.BoneCount = 0u;
		FVertexDeformInstance Combined = MakeInstance(2u, EVertexDeformType::SkinningAndWpo, Wind, Wind,
			true, 40u, 2u);
		Batch.Instances = { Skin, WindOnly, Combined };
		Batch.CurrBones = SkinBone;
		Batch.SourceVertices = Sources;
		MAHO_TEST_REQUIRE_MSG(Context, Run(Batch), F.Error);
		for (U32 Index = 0; Index < 2u; ++Index)
		{
			const auto* SkinV = DeformVertex(F.DeformResult, 0u, Index);
			const auto* WindV = DeformVertex(F.DeformResult, 1u, Index);
			const auto* CombinedV = DeformVertex(F.DeformResult, 2u, Index);
			MAHO_TEST_REQUIRE(Context, SkinV != nullptr && WindV != nullptr && CombinedV != nullptr);
			for (U32 Axis = 0; Axis < 3u; ++Axis)
			{
				const float Rest = Component3(Sources[Index].Position, Axis);
				const float Expected = SkinV->CurrentPosition[Axis] + WindV->CurrentPosition[Axis] - Rest;
				MAHO_TEST_CHECK_MSG(Context,
					Near(CombinedV->CurrentPosition[Axis], Expected, 1.0e-4f),
					std::format("combined skin+wind mismatch at vertex {} axis {}: {} vs {}",
						Index, Axis, CombinedV->CurrentPosition[Axis], Expected));
			}
		}
	}

	F.StopDeform(Context);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) GpuScene.DeformedMotionVectorAndTaaAntiGhosting
// ══════════════════════════════════════════════════════════════════════════════════════════════════

[[nodiscard]] std::uint16_t FloatToHalf(const float Value)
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

[[nodiscard]] float HalfToFloat(const std::uint16_t Half)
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

/// One captured deformed frame: the raster visibility depth and the exported velocity words.
struct FMovieFrame
{
	std::vector<U32> Depth;
	std::vector<std::uint16_t> Velocity;
	U32 Covered{};
};

/// Real device chain: IScene -> IVertexFactory -> IVertexDeform -> IDepthRaster::RecordDeformed ->
/// IMotionVectorExport::RecordDeformed, with the velocity texture copied into a host buffer.
struct FMovieFixture : DepthDev::FFixture
{
	std::unique_ptr<IVertexDeform> Deform;
	std::unique_ptr<IMotionVectorExport> Export;
	FVertexDeformFrame DeformFrame;
	FVertexDeformResult DeformResult;
	FMotionVectorCamera Motion;
	FRHIBufferHandle VelocityRead{};
	FRHIBufferDesc VelocityReadDesc{};
	std::vector<std::uint16_t> VelocityWords;
	U32 Width{}, Height{};

	static void AddPlan(FRDGPlan& Into, const FRDGPlan& Plan)
	{
		Into.Buffers += Plan.Buffers;
		Into.Textures += Plan.Textures;
		Into.Passes += Plan.Passes;
	}

	bool StartMovie(Test::FCaseContext& Context, const U32 InWidth, const U32 InHeight)
	{
		Width = InWidth;
		Height = InHeight;
		MaxPixels = InWidth * InHeight;
		if (!Start(Context))
		{
			return false;
		}
		auto* Gpu = GetService<IGpuScene>();
		Deform = Gpu->CreateVertexDeform();
		Export = Gpu->CreateMotionVectorExport();
		if (!Deform || !Export)
		{
			Error = "CreateVertexDeform or CreateMotionVectorExport returned null";
			return false;
		}
		if (!Deform->Initialize(4u, 4u, 16u, 16u, Error) || !Export->Initialize(Error))
		{
			return false;
		}
		VelocityReadDesc = {};
		VelocityReadDesc.SizeBytes = U64(InWidth) * InHeight * 4u;
		VelocityReadDesc.Usage = ERHIBufferUsage::TransferDst;
		VelocityReadDesc.Memory = ERHIMemoryUsage::GpuToCpu;
		VelocityReadDesc.DebugName = "GpuSkinningWpo.VelocityRead";
		VelocityRead = Rhi->CreateBuffer(VelocityReadDesc);
		if (!VelocityRead.IsValid())
		{
			Error = "velocity readback buffer creation failed";
			return false;
		}
		VelocityWords.assign(static_cast<std::size_t>(InWidth) * InHeight * 2u, 0u);
		return true;
	}

	bool SubmitMovie(const FBatch& SceneBatch, const FView& View, const FVertexDeformBatch& DeformBatch,
		const FMotionVectorCamera& MotionCamera)
	{
		Frame = {};
		Depth = {};
		Texture = {};
		Recorded = false;
		Motion = MotionCamera;
		Feature.Setup = [this, &SceneBatch, &DeformBatch, View](IRDGBuilder& Graph,
			const FFrameAdvance& Advance)
		{
			const GeometryGpu::FPageChange Pin{ 0, 0, 0, Generation, Root };
			if (!Residency->Record(Graph, Advance.Slot, std::span(&Pin, Installed ? 0 : 1), {}, false,
					Frame.Geometry, Error)
				|| !Scene->Record(Graph, Advance.Slot, SceneBatch, Frame.Scene, Error))
			{
				Graph.FailFrame();
				return;
			}
			const auto Use = [&](IRDGBuilder& Builder, const TextureGpu::FTextureFrame& T) -> bool
			{
				FView RenderCamera = View;
				RenderCamera.TextureView = T.View;
				if (!Factory->RecordView(Builder, Advance.Slot, Frame.Scene, Frame.Geometry, T,
						RenderCamera, true, Frame.Vertices, Error)
					|| !Deform->Record(Builder, Frame.Scene, Frame.Geometry, DeformBatch, true, DeformFrame,
						Error)
					|| !Raster->RecordDeformed(Builder, Advance.Slot, Frame.Scene, Frame.Geometry, T,
						RenderCamera, Frame.Vertices, DeformFrame, true, Depth, Error, Sequence))
				{
					return false;
				}
				FRHITextureDesc VelocityDesc{};
				VelocityDesc.Width = RenderCamera.Width;
				VelocityDesc.Height = RenderCamera.Height;
				VelocityDesc.MipLevels = 1;
				VelocityDesc.Format = ERHIFormat::R16G16_SFloat;
				VelocityDesc.Usage = ERHITextureUsage::Storage | ERHITextureUsage::TransferSrc;
				VelocityDesc.DebugName = "GpuSkinningWpo.Velocity";
				const FRDGTextureHandle Velocity = Builder.CreateTransientTexture(VelocityDesc);
				if (!Velocity.IsValid()
					|| !Export->RecordDeformed(Builder, RenderCamera, Frame.Scene, Frame.Geometry,
						Frame.Vertices, Depth, Motion, DeformFrame, Velocity, Error))
				{
					return false;
				}
				const FRDGBufferHandle Target = Builder.ImportExternalBuffer("GpuSkinningWpo.VelocityRead",
					VelocityRead, VelocityReadDesc, ERHIBufferState::TransferDst);
				if (!Target.IsValid())
				{
					return false;
				}
				return Builder.AddPass("GpuSkinningWpo.VelocityRead",
					[=](IRDGPassBuilder& PassBuilder) -> FRDGExecuteFn
					{
						PassBuilder.ReadTexture(Velocity, ERHITextureState::TransferSrc);
						PassBuilder.WriteBuffer(Target, ERHIBufferState::TransferDst);
						return [=](const FRDGPassContext& Pass)
						{
							Pass.CommandList.CopyTextureToBuffer(Pass.GetRHITexture(Velocity),
								Pass.GetRHIBuffer(Target));
						};
					}).IsValid();
			};
			const auto Uploads = std::span(Pinned).first(Installed ? 0 : Pinned.size());
			Recorded = Images
				? Images->Record(Graph, Advance.Slot, Uploads, {}, false, Texture, Error,
					View.TextureView, Use)
				: Use(Graph, {});
			if (!Recorded)
			{
				Graph.FailFrame();
			}
		};
		FRDGPlan Plan = DepthPlan(View.Width, View.Height, Sequence != 0u, true, RasterType, TaskCapacity);
		AddPlan(Plan, GeometryGpu::ResidencyPlan(!Installed));
		if (Images)
		{
			AddPlan(Plan, TextureGpu::ResidencyPlan(!Installed));
		}
		AddPlan(Plan, ScenePlan(!Installed, true, false));
		AddPlan(Plan, KVertexViewPlan);
		AddPlan(Plan, VertexDeformPlan(true));
		AddPlan(Plan, MotionVectorPlan());
		Plan.Textures += 1; // the transient velocity target
		Plan.Passes += 1;   // the velocity readback copy
		// The composed consumer chain keeps more transient buffers live than the sum of the
		// producer plans (each producer may alias differently); reserve a small fixed margin.
		Plan.Buffers += 16;
		Plan.Textures += 4;
		Plan.Passes += 8;
		const U64 Epoch = Execute(&Plan);
		Receipt = Render->GetLastFrameReceipt();
		return Epoch != 0u;
	}

	bool ReadMovie(FMovieFrame& Out)
	{
		GeometryGpu::FGeometryResult Cut;
		if (!Drain())
		{
			Error = "movie frame drain failed";
			return false;
		}
		if (!Residency->Consume(Frame.Geometry, Cut, Error) || Cut.Fault)
		{
			return false;
		}
		if (!Factory->Ready(Frame.Vertices) || !Factory->Consume(Frame.Vertices, Result, Error))
		{
			return false;
		}
		if (!Raster->Ready(Depth) || !Raster->Consume(Depth, Pixels, Error))
		{
			return false;
		}
		if (!Deform->Ready(DeformFrame) || !Deform->Consume(DeformFrame, DeformResult, Error))
		{
			return false;
		}
		if (!Rhi->ReadbackBuffer(VelocityRead,
				std::as_writable_bytes(std::span<std::uint16_t>(VelocityWords.data(), VelocityWords.size()))))
		{
			return false;
		}
		Out.Depth = Pixels.Depth;
		Out.Velocity = VelocityWords;
		Out.Covered = 0u;
		for (const U32 Word : Pixels.Depth)
		{
			if (Word != 0u)
			{
				++Out.Covered;
			}
		}
		return Out.Depth.size() == static_cast<std::size_t>(Width) * Height;
	}

	void StopMovie(Test::FCaseContext& Context)
	{
		if (VelocityRead.IsValid())
		{
			Rhi->DestroyBuffer(VelocityRead);
			VelocityRead = {};
		}
		if (Export)
		{
			MAHO_TEST_CHECK(Context, Export->Close());
			Export.reset();
		}
		if (Deform)
		{
			MAHO_TEST_CHECK(Context, Deform->Close());
			Deform.reset();
		}
		Stop(Context);
	}
};

[[nodiscard]] FMat4 MovieViewProj(const FView& View)
{
	FMat4 Rotation;
	FMat4 Projection;
	if (!View.Matrices(Rotation, Projection))
	{
		return FMat4::Identity();
	}
	return Projection * FMat4::LookAt(View.Position, View.Target, FVec3{ 0.0f, 1.0f, 0.0f });
}

/// Real TAA fixture: one runtime, one device and a real IPostProcessService.
struct FTaaResolveFixture
{
	FEngineRuntime Runtime;
	IRHI* Rhi{};
	IRenderService* Render{};
	IPostProcessService* Post{};
	FRHITextureHandle Scene{};
	FRHITextureHandle Depth{};
	FRHITextureHandle Ldr{};
	FRHITextureHandle Velocity{};
	FRHIBufferHandle ReadBuffer{};
	U32 Width{};
	U32 Height{};
	U32 SlotCursor{};
	bool bLdrInitialized{};
	std::string Error;

	static FPostProcessParams MakeParams()
	{
		FPostProcessParams Params;
		Params.bEnableBloom = false;
		Params.bEnableFxaa = false;
		Params.bAutoExposure = false;
		Params.AntiAliasingType = EAntiAliasingType::Taa;
		Params.Taa.bEnabled = true;
		Params.Taa.bResetHistory = false;
		return Params;
	}

	bool Start(Test::FCaseContext& Context, const U32 InWidth, const U32 InHeight)
	{
		Width = InWidth;
		Height = InHeight;
		FEngineConfig Config;
		Config.NumWorkers = 2;
		Config.FramesInFlight = 2;
		Config.StartupModules = { "Paths", "Config", "Log", "Platform", "ShaderProgram", "RHI", "Render",
			"PostProcess" };
		if (!Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config))
		{
			return false;
		}
		Rhi = GetRHI();
		Render = GetRenderService();
		Post = GetService<IPostProcessService>();
		auto* Pool = Runtime.GetWorkerPool();
		auto* Library = GetShaderProgramLibrary();
		if (Rhi == nullptr || Render == nullptr || Post == nullptr || Pool == nullptr || Library == nullptr)
		{
			Error = "TAA fixture is missing RHI, render, post-process, pool or shader library";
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
		FPostProcessConfig PConfig;
		PConfig.InitialWidth = InWidth;
		PConfig.InitialHeight = InHeight;
		PConfig.Params = MakeParams();
		if (!Post->Initialize(PConfig))
		{
			Error = "post-process initialize failed";
			return false;
		}
		FRHITextureDesc SceneDesc{};
		SceneDesc.Width = Width;
		SceneDesc.Height = Height;
		SceneDesc.MipLevels = 1;
		SceneDesc.Format = ERHIFormat::R16G16B16A16_SFloat;
		SceneDesc.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
		SceneDesc.DebugName = "GpuSkinningWpo.TaaScene";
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
		DepthDesc.DebugName = "GpuSkinningWpo.TaaDepth";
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
		VelocityDesc.DebugName = "GpuSkinningWpo.TaaVelocity";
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
		LdrDesc.DebugName = "GpuSkinningWpo.TaaLdr";
		Ldr = Rhi->CreateTexture(LdrDesc);
		if (!Ldr.IsValid())
		{
			return false;
		}
		FRHIBufferDesc ReadDesc{};
		ReadDesc.SizeBytes = static_cast<std::uint64_t>(Width) * static_cast<std::uint64_t>(Height) * 8u;
		ReadDesc.Usage = ERHIBufferUsage::TransferDst;
		ReadDesc.Memory = ERHIMemoryUsage::GpuToCpu;
		ReadDesc.DebugName = "GpuSkinningWpo.TaaHistoryReadback";
		ReadBuffer = Rhi->CreateBuffer(ReadDesc);
		return ReadBuffer.IsValid();
	}

	static bool UploadColor(IRHI& InRhi, const FRHITextureHandle Texture, const U32 InWidth,
		const U32 InHeight, const std::span<const FVec3> Colors)
	{
		const std::size_t Count = static_cast<std::size_t>(InWidth) * InHeight;
		if (Colors.size() < Count)
		{
			return false;
		}
		std::vector<std::uint16_t> Half(Count * 4u);
		for (std::size_t Index = 0; Index < Count; ++Index)
		{
			Half[(Index * 4u) + 0u] = FloatToHalf(Colors[Index].X);
			Half[(Index * 4u) + 1u] = FloatToHalf(Colors[Index].Y);
			Half[(Index * 4u) + 2u] = FloatToHalf(Colors[Index].Z);
			Half[(Index * 4u) + 3u] = FloatToHalf(1.0f);
		}
		return InRhi.UploadTexture(Texture,
			std::as_bytes(std::span<const std::uint16_t>(Half.data(), Half.size())));
	}

	static bool UploadDepth(IRHI& InRhi, const FRHITextureHandle Texture, const U32 InWidth,
		const U32 InHeight, const std::span<const float> Depths)
	{
		if (Depths.size() < static_cast<std::size_t>(InWidth) * InHeight)
		{
			return false;
		}
		return InRhi.UploadTexture(Texture,
			std::as_bytes(std::span<const float>(Depths.data(), Depths.size())));
	}

	static bool UploadVelocity(IRHI& InRhi, const FRHITextureHandle Texture, const U32 InWidth,
		const U32 InHeight, const std::span<const FVec2> Velocities)
	{
		const std::size_t Count = static_cast<std::size_t>(InWidth) * InHeight;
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
		return InRhi.UploadTexture(Texture,
			std::as_bytes(std::span<const std::uint16_t>(Half.data(), Half.size())),
			FRHITextureCopyRegion{}, ERHITextureState::ShaderRead);
	}

	static std::vector<FVec3> DecodeHistory(const std::span<const std::byte> Bytes, const U32 InWidth,
		const U32 InHeight)
	{
		std::vector<FVec3> Pixels(static_cast<std::size_t>(InWidth) * InHeight);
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

	static bool WaitEpoch(IRHI& InRhi, const std::uint64_t Epoch)
	{
		if (Epoch == 0u)
		{
			return false;
		}
		const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		do
		{
			if (!InRhi.PollFrameEpochs())
			{
				return false;
			}
			if (InRhi.IsFrameEpochComplete(Epoch))
			{
				return true;
			}
			std::this_thread::yield();
		} while (std::chrono::steady_clock::now() < Deadline);
		return false;
	}

	bool RunFrame(const FPostProcessFrameDesc& InDesc, const std::span<const FVec3> Colors,
		const std::span<const float> Depths, const std::span<const FVec2> Velocities,
		std::vector<FVec3>& OutHistory)
	{
		if (!UploadColor(*Rhi, Scene, Width, Height, Colors)
			|| !UploadDepth(*Rhi, Depth, Width, Height, Depths)
			|| !UploadVelocity(*Rhi, Velocity, Width, Height, Velocities))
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
			List->TransitionTexture(Ldr, ERHITextureState::Undefined, ERHITextureState::ColorAttachment);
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
		const FRHITextureHandle History = Post->GetTaaColorTexture();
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
		if (!Rhi->SubmitFrameAndPresent(Slot, std::span<const FRHICommandListHandle>(&Handle, 1), {},
				&Receipt))
		{
			return false;
		}
		if (!WaitEpoch(*Rhi, Receipt.Epoch))
		{
			return false;
		}
		std::vector<std::byte> Bytes(static_cast<std::size_t>(Width) * Height * 8u);
		if (!Rhi->ReadbackBuffer(ReadBuffer, std::as_writable_bytes(std::span(Bytes))))
		{
			return false;
		}
		OutHistory = DecodeHistory(Bytes, Width, Height);
		return true;
	}

	void Stop(Test::FCaseContext& Context)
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

[[nodiscard]] FVertexDeformInstance MakeSkinInstance(const U64 PoseRevision, const bool bFirstFrame,
	const bool bCastShadow)
{
	FVertexDeformInstance Instance;
	Instance.SceneSlot = 0u;
	Instance.DeformType = EVertexDeformType::Skinning;
	Instance.VertexOffset = 0u;
	Instance.VertexCount = 4u;
	Instance.BoneCount = 1u;
	Instance.PoseRevision = PoseRevision;
	Instance.bFirstFrame = bFirstFrame;
	Instance.bCastShadow = bCastShadow;
	return Instance;
}

[[nodiscard]] FVertexDeformBatch MakeSkinBatch(const float Delta, const float PreviousDelta,
	const U64 PoseRevision, const bool bFirstFrame,
	const std::span<const FDeformSourceVertex> Sources)
{
	FVertexDeformBatch Batch;
	Batch.Instances = { MakeSkinInstance(PoseRevision, bFirstFrame, false) };
	Batch.CurrBones = { BoneTranslation(Delta, 0.0f, 0.0f) };
	Batch.PrevBones = { BoneTranslation(PreviousDelta, 0.0f, 0.0f) };
	Batch.SourceVertices = Sources;
	return Batch;
}

void DeformedMotionVectorAndTaaAntiGhosting(Test::FCaseContext& Context)
{
	constexpr U32 Width = 17u;
	constexpr U32 Height = 17u;
	constexpr U32 PixelCount = Width * Height;
	constexpr U32 SequenceFrames = 5u;
	const FView View{ 91u, 0u, { 0.0f, 0.0f, 2.0f }, { 0.0f, 0.0f, 0.0f }, KPi * 0.5f, 1.0f,
		1.0e6f, Width, Height, 0.0f, { 0.0f, 0.0f } };
	FMat4 Rotation;
	FMat4 Projection;
	MAHO_TEST_REQUIRE(Context, View.Matrices(Rotation, Projection));
	const FMat4 ViewProj = MovieViewProj(View);
	FMotionVectorCamera MotionCamera;
	MotionCamera.CurrInvViewProj = PostProcessInvertMatrix(ViewProj);
	MotionCamera.PrevViewProj = ViewProj;
	MotionCamera.CurrViewProj = ViewProj;
	MotionCamera.JitterPixels = { 0.0f, 0.0f };
	MotionCamera.bCameraCut = false;

	// The rest quad is exactly RasterSheet::Quad(); the four source records are the four GPAG
	// original mesh vertex indices so the deformed fetch matches the visibility triangle corners.
	std::vector<FDeformSourceVertex> Sources(4);
	const FVec3 Positions[4] = { { -1.0f, -1.0f, 0.0f }, { 1.0f, -1.0f, 0.0f },
		{ 1.0f, 1.0f, 0.0f }, { -1.0f, 1.0f, 0.0f } };
	for (U32 Index = 0; Index < 4u; ++Index)
	{
		Sources[Index].Position = Positions[Index];
		Sources[Index].Normal = { 0.0f, 0.0f, 1.0f };
		Sources[Index].Tangent = { 1.0f, 0.0f, 0.0f, 1.0f };
		Sources[Index].BoneIndices = { 0u, 0u, 0u, 0u };
		Sources[Index].BoneWeights = { 1.0f, 0.0f, 0.0f, 0.0f };
	}
	FChange Static;
	Static.EntityIndex = 1u;
	Static.EntityGeneration = 7u;
	Static.Instance = 0u;
	Static.BindingSet = static_cast<U32>(Opaque);
	Static.Position = { 0.0f, 0.0f, 0.0f };
	Static.Scale = { 0.6f, 0.6f, 1.0f };
	const FBatch FirstBatch{ Session, true, { Static } };
	const FBatch LaterBatch{ Session, false, {} };

	std::vector<FMovieFrame> Frames;
	Frames.reserve(SequenceFrames);
	{
		FMovieFixture F;
		MAHO_TEST_REQUIRE_MSG(Context, F.StartMovie(Context, Width, Height), F.Error);
		for (U32 Index = 0; Index < SequenceFrames; ++Index)
		{
			const float Delta = 0.5f * static_cast<float>(Index);
			const float PreviousDelta = 0.5f * static_cast<float>(Index == 0u ? 0u : Index - 1u);
			const FVertexDeformBatch Batch = MakeSkinBatch(Delta, PreviousDelta, Index, Index == 0u,
				Sources);
			MAHO_TEST_REQUIRE_MSG(Context,
				F.SubmitMovie(Index == 0u ? FirstBatch : LaterBatch, View, Batch, MotionCamera), F.Error);
			FMovieFrame Frame;
			MAHO_TEST_REQUIRE_MSG(Context, F.ReadMovie(Frame), F.Error);
			MAHO_TEST_CHECK_MSG(Context, F.DeformResult.Fault == 0u,
				"deformed frame reported a fault");
			Frames.push_back(std::move(Frame));
		}
		MAHO_TEST_CHECK_MSG(Context, Frames[0].Covered > 0u && Frames[0].Covered < PixelCount,
			"the deformed quad must cover some but not all of the view");
		// (a) the rigid instance transform is unchanged, yet the deformed visibility shifts:
		//     the vacated left column becomes background and the new right column becomes covered.
		MAHO_TEST_CHECK_MSG(Context, Frames[0].Depth[(8u * Width) + 6u] != 0u
				&& Frames[1].Depth[(8u * Width) + 6u] == 0u,
			"the vacated trailing pixel must become background after the deformation");
		MAHO_TEST_CHECK_MSG(Context, Frames[0].Depth[(8u * Width) + 11u] == 0u
				&& Frames[1].Depth[(8u * Width) + 11u] != 0u,
			"the newly occupied leading pixel must become covered after the deformation");
		// (c) exact deformed velocity for every covered pixel of every deformed frame:
		//     -0.5 local * 0.6 world scale = -0.3 world; the 90 degree 17px view maps that to
		//     -0.3 / (2 * 2 * tan(45)) = -0.075 UV.
		const float ExpectedVelocityX = -0.075f;
		for (U32 Index = 1u; Index < SequenceFrames; ++Index)
		{
			for (U32 Pixel = 0; Pixel < PixelCount; ++Pixel)
			{
				if (Frames[Index].Depth[Pixel] == 0u)
				{
					continue;
				}
				const std::uint16_t* Words = &Frames[Index].Velocity[static_cast<std::size_t>(Pixel) * 2u];
				const float VelocityX = HalfToFloat(Words[0]);
				const float VelocityY = HalfToFloat(Words[1]);
				MAHO_TEST_CHECK_MSG(Context,
					std::fabs(VelocityX - ExpectedVelocityX) < 2.0e-3f
						&& std::fabs(VelocityY) < 2.0e-3f,
					std::format("frame {} pixel {} deformed velocity ({}, {}) != ({}, 0)",
						Index, Pixel, VelocityX, VelocityY, ExpectedVelocityX));
			}
		}
		// The first frame (bFirstFrame) and the camera cut must publish exactly zero.
		{
			bool Zero = true;
			for (std::size_t Index = 0; Index < Frames[0].Velocity.size(); ++Index)
			{
				Zero = Zero && std::fabs(HalfToFloat(Frames[0].Velocity[Index])) < 1.0e-5f;
			}
			MAHO_TEST_CHECK_MSG(Context, Zero, "the first deformed frame must publish zero velocity");
		}
		{
			const FVertexDeformBatch Batch = MakeSkinBatch(3.0f, 2.0f, SequenceFrames, true, Sources);
			MAHO_TEST_REQUIRE_MSG(Context,
				F.SubmitMovie(LaterBatch, View, Batch, MotionCamera), F.Error);
			FMovieFrame FirstFrameMotion;
			MAHO_TEST_REQUIRE_MSG(Context, F.ReadMovie(FirstFrameMotion), F.Error);
			bool Zero = true;
			for (const std::uint16_t Word : FirstFrameMotion.Velocity)
			{
				Zero = Zero && std::fabs(HalfToFloat(Word)) < 1.0e-5f;
			}
			MAHO_TEST_CHECK_MSG(Context, Zero,
				"bFirstFrame must publish exactly zero deformed velocity");
		}
		{
			FMotionVectorCamera CutCamera = MotionCamera;
			CutCamera.bCameraCut = true;
			const FVertexDeformBatch Batch = MakeSkinBatch(3.5f, 3.0f, SequenceFrames + 1u, false,
				Sources);
			MAHO_TEST_REQUIRE_MSG(Context, F.SubmitMovie(LaterBatch, View, Batch, CutCamera), F.Error);
			FMovieFrame CutFrame;
			MAHO_TEST_REQUIRE_MSG(Context, F.ReadMovie(CutFrame), F.Error);
			bool Zero = true;
			for (const std::uint16_t Word : CutFrame.Velocity)
			{
				Zero = Zero && std::fabs(HalfToFloat(Word)) < 1.0e-5f;
			}
			MAHO_TEST_CHECK_MSG(Context, Zero, "a camera cut must publish exactly zero velocity");
		}
		F.StopMovie(Context);
	}

	// (e) Feed the real deformed visibility and velocity into the real TAA resolve. The scene colour
	//     is a bright deformed quad on a dark background. In the trailing (vacated) pixel the real
	//     velocity lets the TAA adopt the background, while a zero-velocity baseline keeps the old
	//     foreground history as a ghost.
	std::vector<FVec3> Colors(PixelCount);
	std::vector<float> Depths(PixelCount);
	std::vector<FVec2> ZeroVelocities(PixelCount, FVec2{ 0.0f, 0.0f });
	{
		FTaaResolveFixture T;
		MAHO_TEST_REQUIRE_MSG(Context, T.Start(Context, Width, Height), T.Error);
		std::vector<FVec3> History;
		std::vector<FVec3> RealAfterShift;
		std::vector<FVec3> ZeroAfterShift;
		for (U32 Mode = 0; Mode < 2u; ++Mode)
		{
			for (U32 Index = 0; Index < SequenceFrames; ++Index)
			{
				std::vector<FVec2> Velocities = ZeroVelocities;
				if (Mode == 0u)
				{
					for (U32 Pixel = 0; Pixel < PixelCount; ++Pixel)
					{
						Velocities[Pixel] = FVec2{
							HalfToFloat(Frames[Index].Velocity[static_cast<std::size_t>(Pixel) * 2u]),
							HalfToFloat(
								Frames[Index].Velocity[(static_cast<std::size_t>(Pixel) * 2u) + 1u]) };
					}
				}
				for (U32 Pixel = 0; Pixel < PixelCount; ++Pixel)
				{
					if (Frames[Index].Depth[Pixel] != 0u)
					{
						Colors[Pixel] = FVec3{ 0.9f, 0.9f, 0.9f };
						Depths[Pixel] = 0.8f;
					}
					else
					{
						Colors[Pixel] = FVec3{ 0.05f, 0.05f, 0.05f };
						Depths[Pixel] = 0.0f;
					}
				}
				FPostProcessFrameDesc Desc{};
				Desc.CurrInvViewProj = MotionCamera.CurrInvViewProj;
				Desc.PrevViewProj = ViewProj;
				Desc.JitterPixels = { 0.0f, 0.0f };
				Desc.PrevJitterPixels = { 0.0f, 0.0f };
				Desc.HistoryViewId = Mode == 0u ? 1u : 2u;
				MAHO_TEST_REQUIRE_MSG(Context,
					T.RunFrame(Desc, Colors, Depths, Velocities, History),
					std::format("TAA deformed frame {} failed", Index));
				if (Index == 1u)
				{
					if (Mode == 0u)
					{
						RealAfterShift = History;
					}
					else
					{
						ZeroAfterShift = History;
					}
				}
			}
		}
		const U32 Vacated = (8u * Width) + 6u;
		const FVec3 RealTrailing = RealAfterShift[Vacated];
		const FVec3 ZeroTrailing = ZeroAfterShift[Vacated];
		MAHO_TEST_CHECK_MSG(Context, RealTrailing.X < 0.3f,
			std::format("the real deformed velocity must clear the vacated pixel, got {}",
				RealTrailing.X));
		MAHO_TEST_CHECK_MSG(Context, ZeroTrailing.X > RealTrailing.X + 0.2f,
			std::format("the zero-velocity baseline must ghost the vacated pixel: real {} vs zero {}",
				RealTrailing.X, ZeroTrailing.X));
		// The leading edge pixel is newly covered at frame 1 and must be crisp (bright).
		const U32 Leading = (8u * Width) + 11u;
		MAHO_TEST_CHECK_MSG(Context, RealAfterShift[Leading].X > 0.7f,
			std::format("the deformed leading edge must stay crisp, got {}", RealAfterShift[Leading].X));
		FPostProcessStats Stats = T.Post->GetStats();
		MAHO_TEST_CHECK_MSG(Context, Stats.TaaPasses > 0u,
			"the real post-process service must have run TAA passes");
		T.Stop(Context);
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) GpuScene.VsmDeformedDynamicZeroStaticRedraw
// ══════════════════════════════════════════════════════════════════════════════════════════════════

[[nodiscard]] FLight VsmSun()
{
	auto Light = DirectDev::Lamp(0);
	Light.CastShadow = true;
	Light.Color = { 1.0f, 0.0f, 0.0f };
	return Light;
}

[[nodiscard]] FVsmBudget VsmPointBudget(const U32 Pages, const U32 Clusters, const bool bCache)
{
	FVsmBudget Budget{ Pages, Clusters, 0.0f, 0.0f, EVsmFilterType::Point };
	Budget.StaticCache = bCache;
	return Budget;
}

[[nodiscard]] FChange VsmBlocker()
{
	auto Change = Plane(1, Opaque, 1);
	Change.Position.Z = 3.0f;
	Change.Scale = { 1.0f, 3.0f, 1.0f };
	return Change;
}

[[nodiscard]] FChange VsmSideCaster(const U32 Id, const float X, const float HalfX, const float HalfY,
	const bool bDynamic)
{
	auto Change = VsmBlocker();
	Change.Instance = Id;
	Change.EntityIndex = Id + 1u;
	Change.Position.X = X;
	Change.Scale = { HalfX, HalfY, 1.0f };
	Change.Dynamic = bDynamic;
	return Change;
}

[[nodiscard]] const U32* VsmPixelRecord(const FDirectResult& Result, const U32 Pixel)
{
	const U32 Stride = KShadowPixelWords + ShadowMaskWords(Result.HighWater)
		+ ShadowFactorWords(Result.HighWater);
	return Result.Shadow.data() + ShadowWords(0, Result.HighWater, true)
		+ (static_cast<U64>(Pixel) * Stride);
}

[[nodiscard]] bool VsmRequested(const FDirectResult& Result, const U32 Pixel, const U32 Slot)
{
	const U32* Record = VsmPixelRecord(Result, Pixel);
	return (Record[KShadowPixelWords + (Slot / 32u)] & (1u << (Slot % 32u))) != 0u;
}

[[nodiscard]] U32 VsmOcclusion(const FDirectResult& Result, const U32 Pixel, const U32 Slot)
{
	const U32 MaskWords = ShadowMaskWords(Result.HighWater);
	const U32* Record = VsmPixelRecord(Result, Pixel);
	return (Record[KShadowPixelWords + MaskWords + (Slot / 2u)] >> (16u * (Slot % 2u))) & 0xffffu;
}

[[nodiscard]] bool VsmIsBlocked(const FDirectResult& Result, const U32 Pixel)
{
	return VsmRequested(Result, Pixel, 0u) && VsmOcclusion(Result, Pixel, 0u) == 65535u;
}

[[nodiscard]] std::array<float, 12> VsmWorldRows(const FChange& Change)
{
	const FMat4 Matrix = FMat4::MakeTRS(Change.Position, Change.RotationEuler, Change.Scale);
	std::array<float, 12> Rows{};
	for (int Row = 0; Row < 3; ++Row)
	{
		for (int Col = 0; Col < 4; ++Col)
		{
			Rows[static_cast<std::size_t>((Row * 4) + Col)] = Matrix.At(Col, Row);
		}
	}
	return Rows;
}

/// Record the complete depth -> direct-lighting chain while the deformed store is live. The depth
/// path uses `RecordDeformed` and the shadow path uses `RecordWithDeform`.
bool SubmitVsmDeform(DirectDev::FDevice& F, IVertexDeform& Deform, FVertexDeformFrame& DeformWork,
	const FBatch& SceneBatch, const FVertexDeformBatch& DeformBatch, const FView& View)
{
	F.Frame = {};
	F.Depth = {};
	F.Texture = {};
	F.Recorded = false;
	F.AfterDepth = [&F, &DeformWork](IRDGBuilder& Graph, std::size_t Slot, const FView& DepthView,
		const FDepthFrame& DepthFrame, bool Inspect) -> bool
	{
		F.Work = {};
		if (!F.Table->Record(Graph, Slot, F.Frame.Scene, F.Sources, F.Work.Lights, F.Error)
			|| !F.Grid->Record(Graph, Slot, F.Work.Lights, DepthView, DepthFrame, Inspect, F.Work.Grid,
				F.Error)
			|| !F.Resolver->Record(Graph, Slot, DepthView, DepthFrame, Inspect, F.Work.Surface, F.Error))
		{
			return false;
		}
		return F.Direct->RecordWithDeform(Graph, Slot, DepthView, DepthFrame, F.Work.Lights, F.Work.Grid,
			F.Work.Surface, DeformWork, Inspect, F.Work.Direct, F.Error);
	};
	F.Feature.Setup = [&F, &SceneBatch, &DeformBatch, &Deform, &DeformWork, View](IRDGBuilder& Graph,
		const FFrameAdvance& Advance)
	{
		const GeometryGpu::FPageChange Pin{ 0, 0, 0, Generation, F.Root };
		if (!F.Residency->Record(Graph, Advance.Slot, std::span(&Pin, F.Installed ? 0 : 1), {}, false,
				F.Frame.Geometry, F.Error)
			|| !F.Scene->Record(Graph, Advance.Slot, SceneBatch, F.Frame.Scene, F.Error))
		{
			Graph.FailFrame();
			return;
		}
		const auto Use = [&](IRDGBuilder& Builder, const TextureGpu::FTextureFrame& T) -> bool
		{
			FView DepthCamera = View;
			DepthCamera.TextureView = T.View;
			if (!F.Factory->RecordView(Builder, Advance.Slot, F.Frame.Scene, F.Frame.Geometry, T,
					DepthCamera, true, F.Frame.Vertices, F.Error)
				|| !Deform.Record(Builder, F.Frame.Scene, F.Frame.Geometry, DeformBatch, true, DeformWork,
					F.Error)
				|| !F.Raster->RecordDeformed(Builder, Advance.Slot, F.Frame.Scene, F.Frame.Geometry, T,
					DepthCamera, F.Frame.Vertices, DeformWork, true, F.Depth, F.Error, F.Sequence))
			{
				return false;
			}
			return F.AfterDepth(Builder, Advance.Slot, DepthCamera, F.Depth, true);
		};
		const auto Uploads = std::span(F.Pinned).first(F.Installed ? 0 : F.Pinned.size());
		F.Recorded = F.Images
			? F.Images->Record(Graph, Advance.Slot, Uploads, {}, false, F.Texture, F.Error,
				View.TextureView, Use)
			: Use(Graph, {});
		if (!F.Recorded)
		{
			Graph.FailFrame();
		}
	};
	FRDGPlan Plan = DepthPlan(View.Width, View.Height, F.Sequence != 0u, true, F.RasterType,
		F.TaskCapacity);
	const auto Add = [&](const FRDGPlan& Extra)
	{
		Plan.Buffers += Extra.Buffers;
		Plan.Textures += Extra.Textures;
		Plan.Passes += Extra.Passes;
	};
	Add(GeometryGpu::ResidencyPlan(!F.Installed));
	if (F.Images)
	{
		Add(TextureGpu::ResidencyPlan(!F.Installed));
	}
	Add(ScenePlan(!F.Installed, true, false));
	Add(KVertexViewPlan);
	Add(VertexDeformPlan(true));
	Add(F.ConsumerPlan);
	Plan.Buffers += 16;
	Plan.Textures += 4;
	Plan.Passes += 8;
	const U64 Epoch = F.Execute(&Plan);
	F.Receipt = F.Render->GetLastFrameReceipt();
	return Epoch != 0u;
}

void VsmDeformedDynamicZeroStaticRedraw(Test::FCaseContext& Context)
{
	DirectDev::FDevice F;
	F.ShadowCasters = true;
	F.Vsm = VsmPointBudget(64u, 3u, true);
	auto Catalog3 = Catalog(false);
	Catalog3.Instances.push_back({ Session, 3u });
	MAHO_TEST_REQUIRE_MSG(Context, F.Enable(Context, 4u, DirectDev::Sheet(), false, 3u, &Catalog3),
		F.Error);
	F.Sources = { VsmSun() };

	auto* Gpu = GetService<IGpuScene>();
	MAHO_TEST_REQUIRE(Context, Gpu != nullptr);
	auto Deform = Gpu->CreateVertexDeform();
	MAHO_TEST_REQUIRE(Context, Deform != nullptr);
	MAHO_TEST_REQUIRE_MSG(Context, Deform->Initialize(4u, 1u, 4u, 4u, F.Error), F.Error);

	// Rest quad vertices for the deformed caster, one per GPAG original mesh vertex.
	std::vector<FDeformSourceVertex> Sources(4);
	const FVec3 Positions[4] = { { -1.0f, -1.0f, 0.0f }, { 1.0f, -1.0f, 0.0f },
		{ 1.0f, 1.0f, 0.0f }, { -1.0f, 1.0f, 0.0f } };
	for (U32 Index = 0; Index < 4u; ++Index)
	{
		Sources[Index].Position = Positions[Index];
		Sources[Index].Normal = { 0.0f, 0.0f, 1.0f };
		Sources[Index].Tangent = { 1.0f, 0.0f, 0.0f, 1.0f };
		Sources[Index].BoneIndices = { 0u, 0u, 0u, 0u };
		Sources[Index].BoneWeights = { 1.0f, 0.0f, 0.0f, 0.0f };
	}

	auto Ground = Plane(0, Opaque, 2);
	Ground.Scale = { 4096.0f, 4096.0f, 1.0f };
	const FChange StaticCaster = VsmSideCaster(1u, -1.2f, 0.4f, 1.5f, false);
	const FChange DynamicCaster = VsmSideCaster(2u, 1.2f, 0.4f, 1.0f, true);
	const FBatch FirstBatch{ Session, true, { Ground, StaticCaster, DynamicCaster } };
	const FBatch LaterBatch{ Session, false, {} };
	const std::array<float, 12> DynamicRows = VsmWorldRows(DynamicCaster);

	std::vector<FDirectResult> Results;
	Results.reserve(4u);
	U64 ColdSceneRevision = 0;
	for (U32 FrameIndex = 0; FrameIndex < 4u; ++FrameIndex)
	{
		const float Delta = 0.75f * static_cast<float>(FrameIndex);
		const float PreviousDelta = 0.75f * static_cast<float>(FrameIndex == 0u ? 0u : FrameIndex - 1u);
		FVertexDeformBatch Batch;
		FVertexDeformInstance Instance;
		Instance.SceneSlot = 2u;
		Instance.Geometry = 0u;
		Instance.DeformType = EVertexDeformType::Skinning;
		Instance.VertexOffset = 0u;
		Instance.VertexCount = 4u;
		Instance.BoneCount = 1u;
		Instance.CurrBoneOffset = 0u;
		Instance.PrevBoneOffset = 0u;
		Instance.PoseRevision = FrameIndex;
		Instance.bFirstFrame = FrameIndex == 0u;
		Instance.bCastShadow = true;
		Instance.BoundsPad = 3.0f;
		Instance.InstanceOrigin = DynamicCaster.Position;
		Instance.WorldRow = DynamicRows;
		Batch.Instances = { Instance };
		Batch.CurrBones = { BoneTranslation(Delta, 0.0f, 0.0f) };
		Batch.PrevBones = { BoneTranslation(PreviousDelta, 0.0f, 0.0f) };
		Batch.SourceVertices = Sources;

		FVertexDeformFrame DeformWork;
		MAHO_TEST_REQUIRE_MSG(Context,
			SubmitVsmDeform(F, *Deform, DeformWork, FrameIndex == 0u ? FirstBatch : LaterBatch, Batch,
				DirectDev::Eye),
			F.Error);
		MAHO_TEST_REQUIRE_MSG(Context, F.ReadAll(F.Frame, F.Depth, F.Work, F.Receipt), F.Error);
		FVertexDeformResult DeformResult;
		MAHO_TEST_REQUIRE_MSG(Context,
			Deform->Ready(DeformWork) && Deform->Consume(DeformWork, DeformResult, F.Error), F.Error);
		MAHO_TEST_CHECK_MSG(Context, DeformResult.Fault == 0u, "VSM deformed frame reported a fault");
		MAHO_TEST_CHECK_MSG(Context, DeformResult.ActiveInstances == 1u,
			"the VSM frame must publish exactly the one deformed caster");
		if (FrameIndex == 0u)
		{
			ColdSceneRevision = F.Value.SceneContentRevision;
		}
		else
		{
			const auto& Header = F.Value.Vsm.Header;
			MAHO_TEST_CHECK_MSG(Context, F.Value.SceneContentRevision == ColdSceneRevision,
				"the rigid instance batch did not change, so SceneContentRevision must stay stable");
			MAHO_TEST_CHECK_MSG(Context, (Header[45] & 2u) == 0u,
				std::format("deformed casters must not force a full VSM invalidation, flags = {}",
					Header[45]));
			MAHO_TEST_CHECK_MSG(Context, Header[53] == 0u,
				std::format("the static shadow slice must have zero dirty pages, got {}", Header[53]));
			MAHO_TEST_CHECK_MSG(Context, Header[58] > 0u,
				std::format("the static shadow cache must hit, got {} hits", Header[58]));
			MAHO_TEST_CHECK_MSG(Context, Header[57] > 0u,
				std::format("the dynamic deformed caster must redraw pages, got {}", Header[57]));
			MAHO_TEST_CHECK_MSG(Context, Header[59] > 0u,
				std::format("the per-bounds local invalidation must fire, got {}", Header[59]));
			MAHO_TEST_CHECK_MSG(Context, Header[60] == Header[57],
				std::format("MergedPages {} must equal DynamicDirtyPages {}", Header[60], Header[57]));
		}
		Results.push_back(F.Value);
	}

	MAHO_TEST_CHECK_MSG(Context, Results.size() == 4u, "expected four VSM frames");
	if (Results.size() == 4u)
	{
		// The static caster's shadow is a fixed footprint; the deformed dynamic caster's shadow must
		// move. The camera pixel (3, 8) sits inside the static caster's footprint [-1.6, -0.8] x.
		const U32 StaticPixel = (8u * DirectDev::Eye.Width) + 3u;
		MAHO_TEST_CHECK_MSG(Context, VsmIsBlocked(Results[0], StaticPixel)
				&& VsmIsBlocked(Results[1], StaticPixel)
				&& VsmIsBlocked(Results[2], StaticPixel)
				&& VsmIsBlocked(Results[3], StaticPixel),
			"the static background caster's shadow must remain intact across every deformed frame");
		U32 Retired = 0;
		U32 Fresh = 0;
		for (U32 Pixel = 0; Pixel < DirectDev::Area; ++Pixel)
		{
			const bool Before = VsmIsBlocked(Results[0], Pixel);
			const bool After = VsmIsBlocked(Results[2], Pixel);
			if (Before && !After)
			{
				++Retired;
			}
			if (!Before && After)
			{
				++Fresh;
			}
		}
		MAHO_TEST_CHECK_MSG(Context, Retired > 0u && Fresh > 0u,
			std::format("the deformed caster shadow must shift: {} retired, {} fresh pixels", Retired,
				Fresh));
		// Every intermediate frame must be a stable cached static layer and a redrawn dynamic layer.
		for (U32 Index = 1u; Index < 4u; ++Index)
		{
			MAHO_TEST_CHECK_MSG(Context, (Results[Index].Vsm.Header[45] & 2u) == 0u
					&& Results[Index].Vsm.Header[53] == 0u,
				std::format("frame {} must keep the static VSM slice intact", Index));
		}
	}

	MAHO_TEST_CHECK(Context, Deform->Close());
	Deform.reset();
	F.Close(Context);
}

} // namespace

MAHO_TEST_CASE("GpuScene.GpuSkinningLbsPrecision", GpuSkinningLbsPrecision)
MAHO_TEST_CASE("GpuScene.FoliageWindWpoPhaseAndNormal", FoliageWindWpoPhaseAndNormal)
MAHO_TEST_CASE("GpuScene.DeformedMotionVectorAndTaaAntiGhosting", DeformedMotionVectorAndTaaAntiGhosting)
MAHO_TEST_CASE("GpuScene.VsmDeformedDynamicZeroStaticRedraw", VsmDeformedDynamicZeroStaticRedraw)
