/// Device contract for exact GPAG fetch, including stale identities and
/// shader-side bounds. Use true GPU dispatches even for negative tests.
#include "TestFramework.h"
#include "PlayerTestProcess.h"

#include <GeometryBuilder/GeometryPagesFormat.h>
#include <GeometryGpu/IGeometryGpu.h>
#include <Render/IRender.h>
#include <Runtime/EngineRuntime.h>
#include <Shader/IShaderProgramLibrary.h>
#include <ShaderRevision.generated.h>

namespace
{
using namespace Maho;
using namespace Maho::GeometryGpu;
namespace GP = GeometryBuilder::Pages;

struct FTable
{
	FTableHeader Header{1, 0x100000001ull, 1, 16, 1};
	FResource Resource{ 0x200000001ull, 0, 0, 24, 1 };
	FOwner Owner{0,Resource.Generation,0,0x300000001ull};
	FMapping Mapping{0,Owner.SlotGeneration,0,1,1};
};
static_assert(sizeof(FTable) == 30*sizeof(U32));

struct FFixture
{
	FEngineRuntime Runtime;
	IGeometryGpu* Gpu{};
	IRHI* Rhi{};
	IRenderService* Render{};
	FTable Table;
	std::vector<std::byte> Directory;
	std::vector<U32> Pool;
	FScan Scan{0,Table.Resource.Generation,Table.Header.Snapshot,0,1,1};
	FReadback Result;
	std::string Error;

	bool Start(Test::FCaseContext& Context)
	{
		FEngineConfig Config;
		Config.NumWorkers = 1;
		Config.StartupModules = { "Paths","Config","Log","Platform","ShaderProgram","RHI","Render","GeometryGpu" };
		if (!Runtime.Initialize(Context.GetArgc(),Context.GetArgv(),Config)) return false;
		Gpu = GetService<IGeometryGpu>();
		Rhi = GetRHI();
		Render = GetRenderService();
		auto* Library = GetShaderProgramLibrary();
		using namespace Test::PlayerProcess;
		const auto ShaderPath = GetExecutableDirectory() / "ShaderLibrary.bin";
		return Gpu && Render && Rhi && Library && Runtime.GetWorkerPool() &&
			Library->LoadLibraryFromFile(WideToUtf8(ShaderPath.wstring()),KShaderRevision,&Error) &&
			Rhi->InitializeForPlatform(2,1) && Rhi->IsHeadless() && Render->Initialize(*Runtime.GetWorkerPool(),2);
	}

	bool Prepare()
	{
		// Preserve a negative zero, two subnormals, a constant and a full
		// 32-bit column crossing a word boundary.
		GeometryBuilder::FCluster C;
		C.Triangles.push_back({0,0,{0,1,2}});
		const float Max = (std::numeric_limits<float>::max)();
		const float Tiny = std::numeric_limits<float>::denorm_min();
		for (U32 I=0; I<3; ++I)
		{
			auto& V = C.Vertices.emplace_back();
			V.PositionId = V.SourceVertex = I;
			V.Position = { I == 1 ? -0.f : 0.f, I == 1 ? 1.f : 0.f, I == 2 ? 1.f : 0.f };
			V.Uv0 = { I == 0 ? -Max : (I == 1 ? Max : -0.f), I == 0 ? Tiny : -Tiny };
		}
		std::vector<std::byte> Bytes;
		if (!GeometryBuilder::ClusterCodec::Encode(C,Bytes)) return false;

		GP::FDirectory D;
		D.Layout.ClusterCount = 1;
		D.Layout.PositionCount = D.PositionCount = D.Layout.VertexCount = 3;
		D.Layout.TriangleCount = 1;
		auto& Section = D.Layout.Sections.emplace_back();
		Section.VertexCount = 3;
		Section.TriangleCount = 1;
		Section.StreamMask = 4;
		D.Pages.resize(1);
		auto& Cluster = D.Clusters.emplace_back();
		Cluster.VertexCount = 3;
		Cluster.TriangleCount = 1;
		Cluster.Bytes = static_cast<U32>(Bytes.size());
		Directory = GP::Wire::Metadata(D);
		Table.Resource.DirectoryWords = static_cast<U32>(Directory.size()/4);
		Table.Mapping.Bytes = Cluster.Bytes+32;
		Pool = { GP::Wire::KMagic,0,1,Table.Mapping.Bytes,0,32,Cluster.Bytes,0 };
		Pool.resize(KPageBytes/4);
		std::memcpy(Pool.data()+8,Bytes.data(),Bytes.size());
		return true;
	}

	bool Run()
	{
		return Gpu->Inspect({Directory,std::as_bytes(std::span(&Table,1)),std::as_bytes(std::span(Pool)),Scan},
			Result,Error);
	}

	void CheckShutdown(Test::FCaseContext& Context)
	{
		Render->Shutdown();
		MAHO_TEST_CHECK(Context,Rhi->GetLiveResourceCount() == 0);
		Rhi->ShutdownDevice();
		MAHO_TEST_CHECK(Context,Rhi->GetLastReclaimedLeakCount() == 0);
		MAHO_TEST_CHECK(Context,Rhi->GetValidationErrorCount() == 0 && Rhi->GetValidationWarningCount() == 0);
	}
};

void Fetch(Test::FCaseContext& Context)
{
	FFixture F;
	MAHO_TEST_REQUIRE(Context,F.Start(Context) && F.Prepare());
	const auto Base = F.Rhi->GetBlockingUploadCount();
	MAHO_TEST_REQUIRE(Context,F.Run());
	MAHO_TEST_CHECK(Context,F.Result.Submitted > 0 && F.Result.Submitted == F.Result.Completed);
	const auto R = F.Result.Record(0);
	MAHO_TEST_REQUIRE(Context,!R.empty() && F.Result.Stream[3] == 1 && F.Result.Record(1).empty());
	MAHO_TEST_CHECK(Context,R[5] == 2 && R[7] == 1 && R[14] == 3 && R[15] == 1);
	const U32 UV = F.Pool[8+5+13*2];
	MAHO_TEST_CHECK(Context,(UV >> 24) == 32 && (UV & 31) != 0);
	const auto V = R.subspan(16);
	MAHO_TEST_CHECK(Context,V[13] == 0xff7fffffu && V[14] == 1u && V[31+13] == 0x7f7fffffu
		&& V[31+14] == 0x80000001u && V[62+13] == 0x80000000u);
	for (U32 I=0; I<3; ++I)
	{
		MAHO_TEST_CHECK(Context,V[93+2+I] == I && V[I*31+1] == I && V[I*31+2] == I);
		MAHO_TEST_CHECK(Context,std::ranges::equal(V.subspan(I*31+3,3),V.subspan(99+I*3,3)));
	}
	MAHO_TEST_CHECK(Context,V[31+3] == 0x80000000u);

	const auto Epoch = F.Result.Submitted;
	F.Scan.PageCount = F.Scan.Capacity = 0;
	MAHO_TEST_REQUIRE(Context,F.Run());
	MAHO_TEST_CHECK(Context,F.Result.Arguments[0] == 0 && F.Result.Arguments[1] == 1 &&
		F.Result.Arguments[2] == 1 && F.Result.Stream[0] == 0 && F.Result.Submitted > Epoch);
	F.Scan.PageCount = 1;
	MAHO_TEST_CHECK(Context,!F.Run() && F.Result.Stream.size() == KHeaderWords &&
		F.Result.Stream[0] == 1 && F.Result.Stream[1] == 0 && F.Result.Stream[2] == 1 &&
		F.Result.Stream[3] == 0 && F.Result.Arguments[0] == 0);
	MAHO_TEST_CHECK(Context,Base == F.Rhi->GetBlockingUploadCount());
	F.CheckShutdown(Context);
}

void Reject(Test::FCaseContext& Context)
{
	FFixture F;
	MAHO_TEST_REQUIRE(Context,F.Start(Context) && F.Prepare());
	const auto Fault = [&](U32& Value,U32 Corrupt,U32 Expected)
	{
		const auto Saved = Value;
		Value = Corrupt;
		const bool Failure = !F.Run() && F.Result.Stream.size() >= KHeaderWords && F.Result.Stream[4] > 0 &&
			F.Result.Stream[5] == Expected && F.Result.Completed && F.Result.Completed == F.Result.Submitted;
		Value = Saved;
		return Failure;
	};
	MAHO_TEST_CHECK(Context,Fault(F.Scan.Generation.Hi,0,1));
	MAHO_TEST_CHECK(Context,Fault(F.Scan.Snapshot.Hi,0,1));
	MAHO_TEST_CHECK(Context,Fault(F.Table.Resource.MappingsOffset,UINT32_MAX,1));
	MAHO_TEST_CHECK(Context,Fault(F.Table.Resource.DirectoryOffset,UINT32_MAX,1));
	MAHO_TEST_CHECK(Context,Fault(F.Table.Mapping.Ready,0,1));
	MAHO_TEST_CHECK(Context,Fault(F.Table.Owner.Page,1,1));
	MAHO_TEST_CHECK(Context,Fault(F.Table.Mapping.Slot,1,1));
	MAHO_TEST_CHECK(Context,Fault(F.Table.Owner.SlotGeneration.Hi,0,1));
	MAHO_TEST_CHECK(Context,Fault(F.Pool[4],UINT32_MAX,3)); // Invalid task identity.
	MAHO_TEST_CHECK(Context,Fault(F.Pool[5],KPageBytes-16,3));
	MAHO_TEST_CHECK(Context,Fault(F.Pool[8+3],UINT32_MAX,3));
	MAHO_TEST_CHECK(Context,Fault(F.Pool[8+78+(F.Pool[8+3]+31)/32],1,3));
	MAHO_TEST_CHECK(Context,Fault(F.Pool[8+5+13*2],UINT32_MAX,4));
	MAHO_TEST_CHECK(Context,Fault(F.Pool[8+4+33*2],3,6)); // Local corner outside [0,3).
	MAHO_TEST_CHECK(Context,F.Result.Stream.size() >= KHeaderWords && F.Result.Stream[9] == 33);
	++F.Table.Owner.SlotGeneration.Hi;
	++F.Table.Mapping.SlotGeneration.Hi;
	++F.Scan.Snapshot.Lo;
	++F.Table.Header.Snapshot.Lo;
	MAHO_TEST_CHECK(Context,F.Run());
	F.CheckShutdown(Context);
}
} // namespace

MAHO_TEST_CASE("GeometryGpu.Fetch",Fetch)
MAHO_TEST_CASE("GeometryGpu.Reject",Reject)
