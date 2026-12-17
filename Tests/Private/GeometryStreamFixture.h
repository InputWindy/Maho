/// Shared GPAG source, read gate and physical stream fixture.
#pragma once

#include <GeometryGpu/GeometryStream.h>
#include <GeometryBuilder/GeometryPages.h>

#include <atomic>
#include <chrono>
#include <thread>

namespace Maho::Test::GeometryStreamFixture
{
using namespace Maho::GeometryGpu;
namespace GP = GeometryBuilder::Pages;
namespace GH = GeometryBuilder::Hierarchy;
using FBytes = std::vector<std::byte>;

template<class T>
bool Until(T Condition)
{
	const auto End = std::chrono::steady_clock::now()+std::chrono::seconds(5);
	do
	{
		if (Condition()) return true;
		std::this_thread::yield();
	} while (std::chrono::steady_clock::now() < End);
	return false;
}

class FSource final : public IVFSBackend
{
public:
	FBytes Image;
	mutable std::atomic<bool> Block{}, Entered{}, Corrupt{};

	EVFSMountType GetBackendType() const noexcept override { return EVFSMountType::Custom; }
	bool IsReadOnly() const noexcept override { return true; }
	bool Exists(std::string_view) const override { return true; }
	bool ReadFile(std::string_view, FBytes&) const override { return false; }
	bool WriteFile(std::string_view, std::span<const std::byte>) override { return false; }
	bool DeleteFile(std::string_view) override { return false; }
	void EnumerateFiles(std::string_view, bool, std::vector<std::string>&) const override {}
	bool GetFileSize(std::string_view, U64& Out) const override { Out = Image.size(); return true; }
	bool ReadFileRange(std::string_view, U64 Offset, std::size_t Count, FBytes& Out) const override
	{
		if (Offset > Image.size() || Count > Image.size()-Offset) return false;
		if (Block.exchange(false))
		{
			Entered = true;
			if (!Until([&]{ return !Entered; })) return false;
		}
		const auto Data = std::span(Image).subspan(Offset,Count);
		Out.assign(Data.begin(), Data.end());
		if (Corrupt && Count) Out.back() ^= std::byte{1};
		return true;
	}
};

/// 16 coincident roots and 512 fine clusters, one triangle each. The 128
/// cluster cap splits groups 8 and 4 across pages 1/2 and 2/3 respectively.
struct FFixture
{
	std::shared_ptr<FSource> Source = std::make_shared<FSource>();
	FBytes Root;
	FStreamResource R;

	bool Open(U32 Seed=1)
	{
		GH::FHierarchy H;
		auto& L = H.Leaves;
		L.VertexCount = L.PositionCount = 1;
		L.ClusterCount = L.TriangleCount = 512;
		auto& S = L.Sections.emplace_back();
		S.VertexCount = 1;
		S.TriangleCount = 512;
		S.MaterialSlotIndex = Seed;
		H.Nodes.resize(528);
		H.Clusters.resize(528);
		for (U32 I=0; I<528; ++I)
		{
			auto& C = H.Clusters[I];
			C.Vertices.emplace_back();
			auto& T = C.Triangles.emplace_back();
			T.bDegenerate = true;
			if (I < 512)
			{
				T.SourceTriangle = I;
				H.Nodes[I].ConsumingGroup = I/32;
			}
			else
			{
				H.Nodes[I].Level = 1;
				H.Nodes[I].GeneratingGroup = I-512;
				// Distinct enclosing LOD spheres make odd-level Morton
				// reversal deterministic, independent of stable tie order.
				H.Nodes[I].LodCenter.X = static_cast<float>(I-512);
				H.Nodes[I].LodRadius = H.Nodes[I].LodCenter.X + 1.0;
				H.Roots.push_back(I);
				auto& G = H.Groups.emplace_back();
				G.Parents.push_back(I);
				for (U32 J=0; J<32; ++J) G.Children.push_back((I-512)*32+J);
			}
		}
		const FVirtualResourceId Dag{GH::KProducerType,GH::KVersion,ComputeSha256(std::as_bytes(std::span(&Seed,1)))};
		FVirtualResourceId Id;
		auto Reader = std::make_shared<FVirtualResourceReader>();
		auto D = std::make_shared<GP::FDirectory>();
		if (!GP::Identity(Dag,Id) || !GP::Build(H,Dag,Source->Image) ||
			!Reader->Open({Source,"",Source->Image.size()},Id) || !GP::DecodeDirectory(*Reader->GetDirectory(),*D) ||
			D->RootPageCount != 1 || D->Pages.size() != 5 || !Reader->ReadPage(1,Root)) return false;
		R = {Generation,Reader,D,{Root}};
		for (const auto& C : {Pair12(),Pair23(),First(),Second()})
		{
			const auto& G = D->Groups[C.Demand.Group];
			if (G.PartCount+1 != C.Pages.size()) return false;
			for (U32 I=0; I<G.PartCount; ++I)
				if (D->Parts[G.FirstPart+I].Page != C.Pages[I+1]) return false;
		}
		return true;
	}

	static constexpr U64 Device = (1ull << 32) + 3;
	static constexpr U64 Generation = (1ull << 32) + 5;
	static constexpr PageStreaming::FReadBudget Budget{2,2,2*KPageBytes,2*KPageBytes};
	static FClosure Pair12(U32 Priority=1) { return {{0,8,Priority,Generation},{0,1,2}}; }
	static FClosure Pair23(U32 Priority=1) { return {{0,4,Priority,Generation},{0,2,3}}; }
	static FClosure First() { return {{0,11,1,Generation},{0,1}}; }
	static FClosure Second() { return {{0,7,1,Generation},{0,2}}; }

	FGeometryStream Stream;
	std::string Error;
	bool Start(U32 Slots, PageStreaming::FReadBudget Limits=Budget)
	{
		return Stream.Start(std::span(&R,1),Slots,Limits,Device,Error) &&
			Stream.Prepare(Device,0,1,Error) && Stream.Changes().size() == 1 &&
			Stream.Submit({Device,1,0}) && Stream.Settled();
	}

	// Owner never waits inside Prepare. Poll from the test until the next
	// change is available, preserving the witnessed ready batch.
	bool Next(U64 Completed)
	{
		bool Valid = true;
		return Until([&]
		{
			if (!Stream.Prepare(Device,Completed,1,Error))
			{
				Valid = false;
				return true;
			}
			if (!Stream.Changes().empty()) return true;
			Valid = Stream.Submit({});
			return !Valid;
		}) && Valid && Stream.Changes().size() == 1;
	}
};
} // namespace Maho::Test::GeometryStreamFixture
